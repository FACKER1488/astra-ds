/* voice_stream.c — голосовое соединение трансляции экрана («Astra DS Video», Go Live, шаг 2).
 * Включается в voice.c (#include, как socks.c) только при -DASTRA_VIDEO: отдельно не компилируется.
 *
 * Второй VW (stream = true) со своим потоком: тот же голосовой шлюз (identify с server_id = rtc_server_id потока,
 * тот же session_id, video:true, streams [screen]), IP discovery, выбор протокола с кодеками opus/H264,
 * описание сессии (op 4) -> op 12 VIDEO {audio_ssrc, video_ssrc, rtx_ssrc, streams[screen]}; DAVE — тем же
 * кодом, что у звонка, но шифратор назначен на video_ssrc с кодеком H264 (libdave оставляет заголовки NAL
 * открытыми). Кадры Annex B от кодера (golive_frame -> voice_stream_frame) -> DAVE -> RTP (PT 101, 90 кГц,
 * FU-A через h264_packetize) -> AES-GCM rtpsize, как голос. Звук — Opus на audio_ssrc (vs_send_audio); входящее — только RTCP.
 * Обычный звонок не затронут: общие функции отличают поток по w->stream / t_stream. Живая проверка — только через
 * координатора (тестовый аккаунт). */
#include "golive.h"

#define VS_PT_H264 105
#define VS_PT_RTX 106
#define VS_MTU 1100
#define VS_QMAX 4

static struct {
    PlatThread *thr;
    atomic_bool stop;
    PlatWake *cmd;
    PlatWake *pace_wk;                           /* пейсер: не сигналится никогда — тихий сон отправки видео */
    PlatMutex *mu;                               /* очередь кадров */
    struct { u8 *p; size_t n; bool key; u32 ts; i64 at; } q[VS_QMAX];
    int qn;
    bool need_key;                               /* очередь протухла: P-кадры не шлём, ждём свежий IDR */
    VW *w;
} VSt;

/* разбор составного RTCP (уже расшифрованного): PT 206 FMT 1 (PLI) / FMT 4 (FIR) -> ключевой кадр;
 * PT 205 FMT 1 (generic NACK: PID + BLP) -> повтор по RTX. Только для своего video_ssrc. */
static bool vs_rtx(VW *w, u16 seq);
static long long vs_rtcp_twcc, vs_rtcp_remb, vs_rtcp_oth;   /* диагностика: что вообще присылает SFU (TWCC/REMB?) */
static atomic_llong vs_remb_bps;                 /* REMB (PT 206 FMT 15): оценка канала зрителем/SFU, бит/с */
/* REMB (draft-alvestrand-rmcat-remb): заголовок 4, sender SSRC 4, media SSRC 4, 'R' 'E' 'M' 'B' 4,
 * num SSRC 1, exp(6)|mantissa(18) 3, далее SSRC'ы. Оценка = mantissa << exp, бит/с.
 * Смещения считаются от начала блока RTCP (p), а не от media SSRC: раньше 'R' искали в [13..15],
 * и в мантиссу попадали буквы «EMB» — оценка выходила 11 Гбит/с, канал не ограничивался вовсе. */
static bool vs_remb_parse(const u8 *p, int len, long long *bps) {
    if (!p || len < 20 || memcmp(p + 12, "REMB", 4)) return false;
    int ns = p[16], exp = p[17] >> 2;
    u32 mant = ((u32)(p[17] & 0x03) << 16) | ((u32)p[18] << 8) | p[19];
    if (ns < 1 || len < 20 + ns * 4 || exp >= 31 || !mant) return false;
    *bps = (long long)mant << exp;
    return true;
}
/* NACK-повторы: SFU повторяет запрос на один и тот же потерянный пакет каждые ~20-30 мс,
 * пока не получит его. Считать каждый повтор отдельной потерей нельзя: один пакет за секунду
 * давал 30-50 «потерь», доля переваливала за 12 %, лестница падала на дно (2 Мбит/с) и там
 * залипала — отсюда «сыплющиеся пиксели». Считаем уникальные пакеты за скользящую секунду. */
static struct { u16 seq; i64 at; } *vs_nack_seen;      /* куча, только на время эфира (не BSS) */
static bool vs_nack_new(u16 seq) {
    if (!vs_nack_seen) vs_nack_seen = xcalloc(2048, sizeof *vs_nack_seen);
    i64 now = now_ms();
    int i = seq & 2047;
    if (vs_nack_seen[i].at && vs_nack_seen[i].seq == seq && now - vs_nack_seen[i].at < 1000) return false;
    vs_nack_seen[i].seq = seq; vs_nack_seen[i].at = now;
    return true;
}
static int vs_rtcp_parse(VW *w, const u8 *p, int n) {
    int got = 0;
    for (int off = 0; off + 12 <= n; ) {
        int fmt = p[off] & 31, pt = p[off + 1], len = ((p[off + 2] << 8) | p[off + 3]) * 4 + 4;
        if (len < 12 || off + len > n) break;
        if (pt == 205 && fmt == 15) vs_rtcp_twcc++;
        else if (pt == 206 && fmt == 15) {
            vs_rtcp_remb++;
            long long rb;
            if (vs_remb_parse(p + off, len, &rb)) atomic_store(&vs_remb_bps, rb);
        }
        else if (pt != 205 && pt != 206) vs_rtcp_oth++;
        u32 media = (u32)p[off + 8] << 24 | (u32)p[off + 9] << 16 | (u32)p[off + 10] << 8 | p[off + 11];
        if (pt == 206 && (fmt == 1 || fmt == 4) && (media == w->vssrc || fmt == 4)) { w->vpli++; got++; share_request_idr(); }
        else if (pt == 205 && fmt == 1 && media == w->vssrc) {
            for (int q = off + 12; q + 4 <= off + len; q += 4) {
                u16 pid = (u16)(p[q] << 8 | p[q + 1]), blp = (u16)(p[q + 2] << 8 | p[q + 3]);
                if (vs_nack_new(pid)) { w->vnack++; got++; }
                vs_rtx(w, pid);
                for (int bit = 0; bit < 16; bit++) if (blp & (1 << bit)) {
                    u16 s = (u16)(pid + bit + 1);
                    if (vs_nack_new(s)) { w->vnack++; got++; }
                    vs_rtx(w, s);
                }
            }
        }
        off += len;
    }
    return got;
}
/* RTP-пакет трансляции (rtpsize AES-GCM): заголовок 12 Б + расширение one-byte 0xBEDE/1 слово открыты (AAD),
 * данные расширения (id 6 playout-delay = 0) и полезная нагрузка шифруются. Возврат — длина пакета, 0 — ошибка. */
static size_t vs_rtp_build(VW *w, u8 pt, u32 ssrc, u16 seq, u32 ts, bool marker, const u8 *p, size_t len, u8 *pkt) {
    if (len > 1300) return 0;
    unsigned char plain[4 + 1400];
    pkt[0] = 0x90;                              /* V=2, X=1 */
    pkt[1] = (unsigned char)((marker ? 0x80 : 0) | pt);
    pkt[2] = (unsigned char)(seq >> 8); pkt[3] = (unsigned char)seq;
    pkt[4] = (unsigned char)(ts >> 24); pkt[5] = (unsigned char)(ts >> 16);
    pkt[6] = (unsigned char)(ts >> 8); pkt[7] = (unsigned char)ts;
    pkt[8] = (unsigned char)(ssrc >> 24); pkt[9] = (unsigned char)(ssrc >> 16);
    pkt[10] = (unsigned char)(ssrc >> 8); pkt[11] = (unsigned char)ssrc;
    pkt[12] = 0xBE; pkt[13] = 0xDE; pkt[14] = 0; pkt[15] = 1;
    plain[0] = (6 << 4) | (3 - 1);              /* id 6 playout-delay (у Discord id 5 — transport-wide-cc), 3 байта = 0 */
    plain[1] = plain[2] = plain[3] = 0;
    memcpy(plain + 4, p, len);
    unsigned char iv[12] = {0};
    w->nonce++;
    iv[0] = (unsigned char)(w->nonce >> 24); iv[1] = (unsigned char)(w->nonce >> 16);
    iv[2] = (unsigned char)(w->nonce >> 8); iv[3] = (unsigned char)w->nonce;
    unsigned char tag[16];
    int pn = (int)len + 4;
    if (!gcm(w->enc, true, w->key, iv, pkt, 16, plain, pn, pkt + 16, tag)) return 0;
    memcpy(pkt + 16 + pn, tag, 16);
    memcpy(pkt + 16 + pn + 16, iv, 4);
    return (size_t)(16 + pn + 20);
}
/* история отправленного видео для NACK -> RTX (~1 с при 30 к/с) */
#define VS_HIST 256
/* ---------- пейсер отправки (ведро токенов) ---------- */
/* Пакеты уходили залпом: IDR ~200 КБ каждые 2 с (sh_gop_ms) — сотни пакетов вспышкой. Узкое место
 * (VLESS-туннель, Wi-Fi, телефон) копило очередь на секунду вперёд — у зрителей фризы и «слайдшоу»,
 * звук застревал за видео (один UDP-поток). Ведро: потолок 3500 кбит/с (пик VBV кодера режима 0;
 * режим 1 — 2000 кбит/с и до потолка не доходит), запас 150 мс, стартует полным — вспышка IDR
 * размазывается. RTX идут через то же ведро: ретрансмиссии не рвут канал поверх вспышки. Звук
 * (десятки кбит/с) и keepalive — мимо ведра: им задержка не нужна (vs_flush_audio ниже). */
/* Потолок ведра не ниже цели кодера (streamtest.c: 5200 кбит/с в режиме 0). 3500 кбит/с были узким
 * местом: очередь кадров (VSt.q) стояла постоянно, share-луп поднимал qp_min до +33 (пиксели) и пропускал
 * кадры (фриз), а зритель получал пачку кадров со старыми метками и доигрывал их ускоренно.
 * 720 Б/мс = 5760 кбит/с: цель 5200 + ключевые и RTX с запасом. Лестница NACK снижает цель кодера —
 * ведро снижается тем же шагом (vs_press_lvl), чтобы соответствие не разъезжалось. */
#define VS_PACE_BASE 720.0                        /* байт/мс при шаге 0: 5760 кбит/с */
#define VS_PACE_MS 12                             /* запас ведра, мс: пакеты идут ровно, а не залпом кадра.
                                                   * 150 мс (108 КБ) копили целый кадр и отправляли его
                                                   * мгновенно: на Wi-Fi это микровсплеск, дропы и NACK-шторм */
static const double vs_pace_f[6] = { 1.0, 0.8, 0.7, 0.6, 0.5, 0.4 };
static double vs_pace_rate(void);
static struct { long long t; double left; } vs_pace;   /* left — байты в ведре сейчас */
static int vs_pace_ms(size_t len) {              /* сколько мс ждать перед отправкой len байт (без сна) */
    long long now = plat_now_us() / 1000;
    double rate = vs_pace_rate();
    vs_pace.left += (double)(now - vs_pace.t) * rate;
    double full = rate * VS_PACE_MS;
    if (vs_pace.left > full) vs_pace.left = full;
    vs_pace.t = now;
    double d = (double)len - vs_pace.left;
    return d <= 0 ? 0 : (int)(d / rate) + 1;
}
static void vs_pace_take(size_t len) { vs_pace.left -= (double)len; }   /* отправили — минус */
static int vs_urgent;                            /* срочность пакетов текущего кадра: 0 обычный, 1 RTX, 2 IDR (ставит vs_send_frame; читает vs_rtp) */
static u16 vs_key_seq; static int vs_key_n; static i64 vs_key_at;   /* самоповтор IDR через ~60 мс: частично дошедший ключевой = толстые блоки каши до следующего IDR; повтор достраивает кэш SFU и картинку зрителя */
static void vs_pace_send(VW *w, const u8 *pkt, size_t k, int urgent);   /* тело ниже: звук не должен ждать вспышку */

/* ---------- давление канала: лестница битрейта по доле NACK от отправленных пакетов ---------- */
/* Шторм NACK шёл в лестницу абсолютным числом (>40/с): одна вспышка IDR (десятки пакетов) или повторные
 * NACK на один и тот же пакет роняли шаг до дна, и лестница там залипала — цель кодера 0.4*5200 = 2080 кбит/с,
 * отсюда «пиксели сыплются». Теперь порог — ДОЛЯ: NACK-событий на отправленный пакет за секунду.
 * 12% и не меньше 20 событий — шаг вниз; тише 2% три секунды подряд — шаг вверх. PLI в лестницу НЕ идёт:
 * PLI может прийти с последней мили SFU -> зритель (наш аплинк ни при чём), а NACK приходит от SFU —
 * это потеря именно на нашем участке. vs_press_step() сильная здесь (файл только в video-сборке);
 * слабую заглушку 0 на всякий случай держит streamtest.c. */
typedef struct { long long nacks, sent; int step, quiet; } VsPressState;
static VsPressState vs_press_st;
static atomic_int vs_press_lvl;                  /* шаг 0..5: share-луп читает из своего потока */
static long long vs_dbg_nack, vs_dbg_pli, vs_dbg_rtx, vs_dbg_sent;   /* диагностика: прошлая секунда для дельт */
static long long vs_dbg_twcc, vs_dbg_remb, vs_dbg_oth, vs_dbg_late;
static long long vs_late_drop;                   /* кадры, срезанные по возрасту (живой эфир вместо очереди) */
static long long vs_age_sum, vs_age_max, vs_age_n;      /* диагностика: возраст кадра от кодера до конца отправки */
/* потолок ведра для текущего шага лестницы: цель кодера (5200 * фактор) + запас на ключевые/RTX.
 * REMB от SFU — отдельный, более точный сигнал: ведро держим на 10% выше оценки, кодеру отдаём 0.9. */
static double vs_pace_rate(void) {
    int s = atomic_load(&vs_press_lvl);
    if (s < 0) s = 0; else if (s > 5) s = 5;
    double f = vs_pace_f[s];
    long long rb = atomic_load(&vs_remb_bps);
    if (rb >= 300000) {
        /* Ведро = 1.1 * REMB. Раньше делили на цель кодера (5.2 Мбит/с) при базе 5.76:
         * получалось 1.22 * REMB, то есть на 22 % выше оценки канала — отсюда потери
         * именно на вспышках ключевых кадров. Считаем от базы ведра, чтобы 1.1 означало 1.1. */
        double rf = (double)rb * 1.1 / (VS_PACE_BASE * 1000.0 * 8);
        if (rf < f) f = rf;
        if (f < 0.3) f = 0.3;
    }
    return VS_PACE_BASE * f;
}
long long voice_stream_remb(void) { return atomic_load(&vs_remb_bps); }
static int vs_press_next(VsPressState *p, long long nacks, long long sent) {
    long long dn = nacks - p->nacks;             /* уникальные NACK-пакеты за последнюю секунду */
    long long ds = sent - p->sent;               /* отправленные пакеты видео за ту же секунду */
    p->nacks = nacks; p->sent = sent;
    if (ds <= 0) return p->step;                 /* нечего мерить: не роняем и не растим вслепую */
    double loss = (double)dn / (double)ds;       /* доля потерянных пакетов (повторы одного и того же не в счёт) */
    if (loss > 0.12 && dn >= 20) { if (p->step < 5) p->step++; p->quiet = 0; }
    else if (loss < 0.02) { if (p->step > 0 && ++p->quiet >= 3) { p->step--; p->quiet = 0; } }
    else p->quiet = 0;                           /* единичные потери — не тишина, но и не рост */
    return p->step;
}
int vs_press_step(void) { return atomic_load(&vs_press_lvl); }

static struct { u16 seq; u32 ts; bool marker, used; u16 len; u8 p[1300]; } *vs_hist;
static void vs_rtp(void *u, const u8 *p, size_t len, bool marker) {
    VW *w = u;
    if (w->udp < 0 || !w->session_ready || len > 1300) return;
    unsigned char pkt[16 + 4 + 1400 + 20];
    size_t k = vs_rtp_build(w, VS_PT_H264, w->vssrc, w->vseq, w->vts, marker, p, len, pkt);
    if (!k) return;
    vs_pace_send(w, pkt, k, vs_urgent);          /* через ведро: вспышка кадра не бьёт в канал залпом; IDR - срочно */
    if (!vs_hist) vs_hist = calloc(VS_HIST, sizeof *vs_hist);
    if (vs_hist) {
        int i = w->vseq % VS_HIST;
        vs_hist[i].seq = w->vseq; vs_hist[i].ts = w->vts; vs_hist[i].marker = marker; vs_hist[i].used = true;
        vs_hist[i].len = (u16)len; memcpy(vs_hist[i].p, p, len);
    }
    w->vseq++;
    w->vsent++;
    w->vbytes += k;
}
/* RTX (RFC 4588): PT 106, ssrc rtx, свой номер; полезная нагрузка = исходный номер (2 Б) + исходная нагрузка */
static bool vs_rtx(VW *w, u16 seq) {
    if (!vs_hist || !w->vrtx) return false;
    int i = seq % VS_HIST;
    if (!vs_hist[i].used || vs_hist[i].seq != seq) return false;
    u8 pl[2 + 1300], pkt[16 + 4 + 1400 + 20];
    pl[0] = (u8)(seq >> 8); pl[1] = (u8)seq;
    memcpy(pl + 2, vs_hist[i].p, vs_hist[i].len);
    size_t k = vs_rtp_build(w, VS_PT_RTX, w->vrtx, w->vrtx_seq, vs_hist[i].ts, vs_hist[i].marker, pl, (size_t)vs_hist[i].len + 2, pkt);
    if (!k) return false;
    vs_pace_send(w, pkt, k, 1);                  /* ретрансмиссии - срочно (borrow): иначе зритель бросает кадр и просит IDR */
    w->vrtx_seq++;
    w->vrtx_sent++;
    return true;
}
/* Входящий RTCP (rtpsize: первые 8 Б открыты, остальное — AES-GCM, суффикс nonce 4 Б): PLI/FIR -> ключевой кадр,
 * NACK -> повтор по RTX. Возврат: сколько обратной связи разобрано. */
static int vs_rtcp_in(VW *w, const u8 *b, int n) {
    if (n < 8 + 16 + 4 || (b[0] >> 6) != 2 || b[1] < 200 || b[1] > 206) return 0;
    int cn = n - 8 - 16 - 4;
    u8 full[1500];
    if (cn <= 0 || 8 + cn > (int)sizeof full) return 0;
    unsigned char iv[12] = {0}, tag[16];
    memcpy(iv, b + n - 4, 4);
    memcpy(tag, b + n - 20, 16);
    memcpy(full, b, 8);
    if (!gcm(w->dec, false, w->key, iv, b, 8, b + 8, cn, full + 8, tag)) return 0;
    return vs_rtcp_parse(w, full, 8 + cn);
}
/* RTCP SR (RFC 3550) по видео-ssrc: заголовок 8 байт открыт (AAD), тело 20 байт шифруется, как у них */
static void vs_rtcp_sr(VW *w) {
    if (w->udp < 0 || !w->session_ready || !w->vssrc || !w->vsent) return;
    unsigned char pkt[8 + 20 + 20], body[20];
    pkt[0] = 0x80; pkt[1] = 0xC8; pkt[2] = 0x00; pkt[3] = 0x06;
    pkt[4] = (unsigned char)(w->vssrc >> 24); pkt[5] = (unsigned char)(w->vssrc >> 16);
    pkt[6] = (unsigned char)(w->vssrc >> 8); pkt[7] = (unsigned char)w->vssrc;
    i64 ms = wall_ms();
    u32 msw = (u32)(ms / 1000 + 2208988800LL), lsw = (u32)((double)(ms % 1000) / 1000.0 * 4294967296.0);
    u32 v[5] = { msw, lsw, w->vts, (u32)w->vsent, (u32)w->vbytes };
    for (int i = 0; i < 5; i++) { body[i * 4] = (unsigned char)(v[i] >> 24); body[i * 4 + 1] = (unsigned char)(v[i] >> 16); body[i * 4 + 2] = (unsigned char)(v[i] >> 8); body[i * 4 + 3] = (unsigned char)v[i]; }
    unsigned char iv[12] = {0};
    w->nonce++;
    iv[0] = (unsigned char)(w->nonce >> 24); iv[1] = (unsigned char)(w->nonce >> 16);
    iv[2] = (unsigned char)(w->nonce >> 8); iv[3] = (unsigned char)w->nonce;
    unsigned char tag[16];
    if (!gcm(w->enc, true, w->key, iv, pkt, 8, body, 20, pkt + 8, tag)) return;
    memcpy(pkt + 28, tag, 16);
    memcpy(pkt + 44, iv, 4);
    vudp_send(w, pkt, 48);
}
/* Прогон 11: P-кадры у зрителя расшифровываются, ключевые (SPS+PPS+IDR) — нет. Причина: депакетизатор WebRTC
 * зрителя (video_rtp_depacketizer_h264 -> SpsVuiRewriter) ПЕРЕПИСЫВАЕТ SPS без VUI/bitstream_restriction ещё до
 * расшифровки, и байты кадра расходятся с зашифрованными. Отправитель WebRTC делает это до шифрования. Делаем так же:
 * SPS без VUI получает VUI только с bitstream_restriction (max_num_reorder_frames = 0, max_dec_frame_buffering =
 * max_num_ref_frames) — ровно то, что зритель считает «VUI в порядке» и уже не трогает. */
typedef struct { const u8 *b; size_t n, pos; bool bad; } VBr;
typedef struct { u8 *b; size_t cap, pos; bool bad; } VBw;
static unsigned vbr_bit(VBr *r) { if (r->pos >= r->n * 8) { r->bad = true; return 0; } unsigned v = (r->b[r->pos >> 3] >> (7 - (r->pos & 7))) & 1; r->pos++; return v; }
static unsigned vbr_bits(VBr *r, int k) { unsigned v = 0; while (k--) v = v << 1 | vbr_bit(r); return v; }
static unsigned vbr_ue(VBr *r) { int z = 0; while (!vbr_bit(r) && !r->bad && z < 32) z++; return z >= 32 ? (r->bad = true, 0) : ((1u << z) - 1 + vbr_bits(r, z)); }
static void vbw_bit(VBw *w, unsigned v) {
    if (w->pos >= w->cap * 8) { w->bad = true; return; }
    if (!(w->pos & 7)) w->b[w->pos >> 3] = 0;
    if (v) w->b[w->pos >> 3] |= (u8)(0x80 >> (w->pos & 7));
    w->pos++;
}
static void vbw_bits(VBw *w, unsigned v, int k) { while (k--) vbw_bit(w, (v >> k) & 1); }
static void vbw_ue(VBw *w, unsigned v) { unsigned x = v + 1; int k = 0; while ((x >> k) > 1) k++; vbw_bits(w, 0, k); vbw_bits(w, x, k + 1); }
static unsigned vcp_bits(VBr *r, VBw *w, int k) { unsigned v = vbr_bits(r, k); vbw_bits(w, v, k); return v; }
static unsigned vcp_ue(VBr *r, VBw *w) { unsigned v = vbr_ue(r); vbw_ue(w, v); return v; }
/* nal — SPS с заголовком (0x67), без старт-кода; out — новый NAL (с заголовком). 0 — оставить как есть. */
static size_t vs_sps_vui(const u8 *nal, size_t n, u8 *out, size_t cap) {
    if (n < 4 || n > 256 || (nal[0] & 31) != 7) return 0;
    u8 rb[256];
    size_t rn = 0;
    for (size_t i = 1; i < n; i++) {           /* RBSP: убрать 0x03 после 00 00 */
        if (i >= 3 && nal[i] == 3 && nal[i - 1] == 0 && nal[i - 2] == 0 && rn >= 2 && rb[rn - 1] == 0 && rb[rn - 2] == 0) continue;
        rb[rn++] = nal[i];
    }
    u8 wb[300];
    VBr r = { rb, rn, 0, false };
    VBw w = { wb, sizeof wb, 0, false };
    unsigned prof = vcp_bits(&r, &w, 8);
    vcp_bits(&r, &w, 16);                       /* constraint flags + level */
    vcp_ue(&r, &w);                             /* sps id */
    if (prof == 100 || prof == 110 || prof == 122 || prof == 244 || prof == 44 || prof == 83 || prof == 86 || prof == 118 || prof == 128 || prof == 138 || prof == 139 || prof == 134 || prof == 135) {
        if (vcp_ue(&r, &w) == 3) vcp_bits(&r, &w, 1);
        vcp_ue(&r, &w); vcp_ue(&r, &w); vcp_bits(&r, &w, 1);
        if (vcp_bits(&r, &w, 1)) return 0;     /* матрицы квантования — не разбираем */
    }
    vcp_ue(&r, &w);                             /* log2_max_frame_num_minus4 */
    unsigned poc = vcp_ue(&r, &w);
    if (poc == 0) vcp_ue(&r, &w);
    else if (poc == 1) {
        vcp_bits(&r, &w, 1); vcp_ue(&r, &w); vcp_ue(&r, &w);   /* se — тем же кодом ue */
        unsigned c = vcp_ue(&r, &w);
        if (c > 255) return 0;
        for (unsigned i = 0; i < c; i++) vcp_ue(&r, &w);
    }
    unsigned refs = vcp_ue(&r, &w);             /* max_num_ref_frames */
    vcp_bits(&r, &w, 1);                        /* gaps */
    vcp_ue(&r, &w); vcp_ue(&r, &w);             /* размеры в макроблоках */
    if (!vcp_bits(&r, &w, 1)) vcp_bits(&r, &w, 1);   /* frame_mbs_only / mb_adaptive */
    vcp_bits(&r, &w, 1);                        /* direct_8x8 */
    if (vcp_bits(&r, &w, 1)) { vcp_ue(&r, &w); vcp_ue(&r, &w); vcp_ue(&r, &w); vcp_ue(&r, &w); }   /* обрезка */
    if (r.bad || w.bad) return 0;
    if (vbr_bit(&r)) return 0;                  /* VUI уже есть — не трогаем */
    vbw_bit(&w, 1);                             /* vui_parameters_present_flag */
    vbw_bits(&w, 0, 5);                         /* aspect_ratio, overscan, video_signal, chroma_loc, timing: нет */
    vbw_bits(&w, 0, 3);                         /* nal_hrd, vcl_hrd, pic_struct: нет */
    vbw_bit(&w, 1);                             /* bitstream_restriction_flag */
    vbw_bit(&w, 1);                             /* motion_vectors_over_pic_boundaries */
    vbw_ue(&w, 2); vbw_ue(&w, 1);               /* max_bytes_per_pic_denom, max_bits_per_mb_denom (как WebRTC) */
    vbw_ue(&w, 16); vbw_ue(&w, 16);             /* log2_max_mv_length h/v */
    vbw_ue(&w, 0);                              /* max_num_reorder_frames */
    vbw_ue(&w, refs);                           /* max_dec_frame_buffering */
    vbw_bit(&w, 1);                             /* rbsp_stop_one_bit */
    while (w.pos & 7) vbw_bit(&w, 0);
    if (w.bad) return 0;
    size_t wn = w.pos / 8, k = 0;
    if (cap < 1 + wn * 3 / 2 + 2) return 0;
    out[k++] = nal[0];
    int z = 0;
    for (size_t i = 0; i < wn; i++) {           /* обратно в NAL: 0x03 после 00 00 перед байтом <= 3 */
        if (z >= 2 && wb[i] <= 3) { out[k++] = 3; z = 0; }
        out[k++] = wb[i];
        z = wb[i] == 0 ? z + 1 : 0;
    }
    return k;
}
/* Прогон 9: у зрителя «Decrypt failed, no valid cryptor found» при ключе нашего поколения 0. Зритель (WebRTC)
 * собирает кадр из RTP с длинными старт-кодами 00 00 00 01 перед каждым NAL — DAVE проверяет тег по ЭТИМ байтам.
 * Кодер даёт и короткие 00 00 01: шифруем кадр уже в том виде, в каком его соберёт зритель (все старт-коды — 4 байта). */
static u8 *vs_long_startcodes(const u8 *f, size_t n, size_t *on) {
    size_t ocap = n + n / 3 + 16 + 512;
    u8 *o = malloc(ocap);
    if (!o) return NULL;
    size_t k = 0, i = 0;
    while (i + 3 <= n) {
        size_t s;
        if (f[i] == 0 && f[i + 1] == 0 && f[i + 2] == 1) s = i + 3;
        else if (i + 4 <= n && f[i] == 0 && f[i + 1] == 0 && f[i + 2] == 0 && f[i + 3] == 1) s = i + 4;
        else { i++; continue; }
        size_t e = s;
        while (e + 3 <= n && !(f[e] == 0 && f[e + 1] == 0 && (f[e + 2] == 1 || (f[e + 2] == 0 && e + 3 < n && f[e + 3] == 1)))) e++;
        if (e + 3 > n) e = n;
        o[k++] = 0; o[k++] = 0; o[k++] = 0; o[k++] = 1;
        size_t sv = (f[s] & 31) == 7 ? vs_sps_vui(f + s, e - s, o + k, ocap - k) : 0;
        if (sv) k += sv;
        else { if (k + (e - s) > ocap) { free(o); return NULL; } memcpy(o + k, f + s, e - s); k += e - s; }
        i = e;
    }
    *on = k;
    return o;
}
/* кадр -> длинные старт-коды -> DAVE (если сессия E2EE) -> RTP */
static void vs_send_frame(VW *w, const u8 *f0, size_t n0, u32 ts, bool key) {
    if (!w->session_ready || !w->vssrc) return;
    if (!w->dave || !w->dave_on) return;        /* GL-1: только под DAVE; без E2EE видео не уходит никогда */
    size_t n = 0;
    u8 *norm = vs_long_startcodes(f0, n0, &n);
    if (!norm || !n) { free(norm); return; }
    const u8 *f = norm;
    const u8 *out = f;
    size_t on = n;
    u8 *enc = NULL;
    {
        size_t cap = daveEncryptorGetMaxCiphertextByteSize(w->denc, DAVE_MEDIA_TYPE_VIDEO, n);
        enc = malloc(cap);
        size_t wr = 0;
        int rc = enc ? (int)daveEncryptorEncrypt(w->denc, DAVE_MEDIA_TYPE_VIDEO, w->vssrc, f, n, enc, cap, &wr) : -1;
        if (rc != DAVE_ENCRYPTOR_RESULT_CODE_SUCCESS) { w->vdave_fail++; free(enc); free(norm); return; }
        w->vdave_ok++;
        out = enc;
        on = wr;
    }
    w->vts = ts;
    vs_urgent = key ? 2 : 0;                     /* IDR - срочный: заморозка зрителя = время его доставки */
    u16 seq0 = w->vseq;
    h264_packetize(out, on, VS_MTU, vs_rtp, w);
    vs_urgent = 0;
    if (key) {                                   /* запланировать самоповтор IDR (stream_thread): не сразу - рвётся вместе с вспышкой */
        vs_key_seq = seq0;
        vs_key_n = (int)(u16)(w->vseq - seq0);
        vs_key_at = now_ms() + 60;
    }
    free(enc);
    free(norm);
}

/* Звук трансляции (дизайнер, 10.11): Opus 48 кГц стерео 20 мс от захвата звука (streamtest.c) -> очередь ->
 * поток трансляции: DAVE (ssrc звука назначен на OPUS) -> RTP PT 120 на audio_ssrc, как голос звонка (rtp_send).
 * Видео-путь не затронут. Только под DAVE (send_opus сам не шлёт без dave_on). */
#define VS_AQ 16
static struct { u8 p[1276]; u16 n; u32 ts; } *vs_aq;   /* 1276 — наибольший кадр Opus; куча, только на время эфира (не BSS) */
static int vs_aqn;
static long long vs_asent;
static void vs_send_audio(VW *w, const u8 *p, int n, u32 ts) {
    if (!w->session_ready || !w->ssrc || !w->dave || !w->dave_on) return;
    w->rtp_ts = ts;
    send_opus(w, p, n);
    vs_asent++;
}
void voice_stream_audio(const u8 *opus, size_t n, u32 ts48k) {
    if (!VSt.thr || !n || n > sizeof vs_aq[0].p) return;
    mutex_lock(VSt.mu);
    if (!vs_aq) vs_aq = xcalloc(VS_AQ, sizeof *vs_aq);
    if (vs_aqn == VS_AQ) {                       /* поток трансляции не успевает — старый кадр звука выбросить */
        memmove(vs_aq, vs_aq + 1, (size_t)(VS_AQ - 1) * sizeof vs_aq[0]);
        vs_aqn--;
    }
    memcpy(vs_aq[vs_aqn].p, opus, n);
    vs_aq[vs_aqn].n = (u16)n;
    vs_aq[vs_aqn].ts = ts48k;
    vs_aqn++;
    mutex_unlock(VSt.mu);
    wake_signal(VSt.cmd);
}

/* Пока пейсер ждёт токен для видео — вычерпать звук: он не должен стоять за вспышкой IDR
 * (иначе каждые 4 с звук зрителя запаздывал на длину вспышки). Вызывается только при live. */
static void vs_flush_audio(VW *w) {
    u8 ap[sizeof vs_aq[0].p];
    for (;;) {
        int an;
        u32 ats;
        mutex_lock(VSt.mu);
        if (!vs_aqn) { mutex_unlock(VSt.mu); break; }
        an = vs_aq[0].n;
        ats = vs_aq[0].ts;
        memcpy(ap, vs_aq[0].p, (size_t)an);
        memmove(vs_aq, vs_aq + 1, (size_t)(vs_aqn - 1) * sizeof vs_aq[0]);
        vs_aqn--;
        mutex_unlock(VSt.mu);
        vs_send_audio(w, ap, an, ats);
        wipe(ap, sizeof ap);
    }
}
/* urgent: 0 - обычный пакет (ждёт токены), 1 - RTX (в долг до запаса ведра: кадр с дыркой живёт один такт, 33 мс),
 * 2 - IDR (в долг до двойного запаса: заморозка зрителя - это время доставки ключевого кадра, он важнее стоящих за
 * ним P-кадров; туннель на TCP, вспышку поглотит его буфер - потерь не будет) */
static void vs_pace_send(VW *w, const u8 *pkt, size_t k, int urgent) {   /* досидеть до токена и отправить */
    for (;;) {
        int ms = vs_pace_ms(k);
        if (ms <= 0) break;                      /* токены есть - шлём */
        double loan = urgent == 2 ? -vs_pace_rate() * VS_PACE_MS * 2 : -vs_pace_rate() * VS_PACE_MS;
        if (urgent && vs_pace.left > loan) break;   /* срочный - в долг */
        vs_flush_audio(w);                       /* звук уходит сразу, пока видео копит токен */
        if (atomic_load(&VSt.stop)) return;
        if (VSt.pace_wk) {
            Waitable wt = wake_waitable(VSt.pace_wk);   /* не сигналится никогда: тихий сон до 60 мс */
            plat_wait(&wt, 1, ms < 60 ? ms : 60);
        } else plat_sleep_ms(ms < 60 ? ms : 60);
    }
    if (!atomic_load(&VSt.stop)) { vudp_send(w, pkt, k); vs_pace_take(k); }
}

static void vs_status(VoicePhase ph, const char *err) { golive_vstatus((int)ph, err); }

static int stream_thread(void *arg) {
    VW *w = arg;
    t_stream = true;
    thread_audio_priority();
    plat_timer_hires(true);                      /* пейсер спит 1-3 мс: без таймера высокого разрешения шаг 15,6 мс */
    vs_pace.t = plat_now_us() / 1000;
    vs_pace.left = vs_pace_rate() * VS_PACE_MS;   /* ведро стартует полным */
    memset(&vs_press_st, 0, sizeof vs_press_st); /* лестница с нуля на каждый эфир */
    atomic_store(&vs_press_lvl, 0);
    atomic_store(&vs_remb_bps, 0);               /* чужой REMB прошлого эфира не должен резать новый */
    if (vs_nack_seen) memset(vs_nack_seen, 0, 2048 * sizeof *vs_nack_seen);   /* повторы NACK прошлого эфира не считаем новыми */
    VSt.need_key = false;
    vs_key_at = 0;                               /* самоповтор IDR - только в этом эфире */
    w->udp = -1;
    socks_reset(&w->sx);
    w->enc = EVP_CIPHER_CTX_new();
    w->dec = EVP_CIPHER_CTX_new();
    bool proxy_bad = false;
    if (!ws_connect(w, 10, &proxy_bad)) {
        if (!atomic_load(&VSt.stop)) vw_net_error(w, ui_tr("сервер трансляции недоступен"), ui_tr("VLESS: сервер трансляции недоступен через туннель"));
        goto out;
    }
    bool live = false, started = false, waiting = false;
    while (!atomic_load(&VSt.stop)) {
        Waitable wt[4];
        int n = 0;
        if (w->ws_wait) wt[n++] = sockwait_get(w->ws_wait);
        if (w->sx_wait) wt[n++] = sockwait_get(w->sx_wait);
        if (w->udp_wait && w->session_ready) wt[n++] = sockwait_get(w->udp_wait);
        wt[n++] = wake_waitable(VSt.cmd);
        i64 now = now_ms();
        i64 t = w->next_hb ? w->next_hb : now + 1000;
        plat_wait(wt, n, (int)(t > now ? (t - now < 1000 ? t - now : 1000) : 0));
        wake_clear(VSt.cmd);
        if (w->sx_wait) {
            sockwait_clear(w->sx_wait);
            if (!socks_alive(&w->sx)) { vw_net_error(w, "", ui_tr("VLESS: туннель для трансляции оборвался")); break; }
        }
        if (w->ws_wait) { sockwait_clear(w->ws_wait); vw_read_ws(w); }
        if (atomic_load(&VSt.stop)) break;
        if (w->ws_dead) { vs_status(VS_FAILED, ui_tr("соединение трансляции оборвалось")); break; }
        if (w->udp_wait) {                       /* входящее нам не нужно — вычерпать */
            sockwait_clear(w->udp_wait);
            unsigned char pk[2048];
            int k;
            for (int g = 0; g < 128 && (k = vudp_recv(w, pk, sizeof pk)) >= 0; g++) if (k > 0) vs_rtcp_in(w, pk, k);   /* PLI/FIR/NACK */
        }
        now = now_ms();
        if (w->next_hb && now >= w->next_hb) {
            if (!w->hb_acked && w->hb_interval) { vs_status(VS_FAILED, ui_tr("сервер трансляции не отвечает")); break; }
            vw_heartbeat(w);
            w->next_hb = now + (w->hb_interval ? w->hb_interval : 15000);
        }
        if (w->session_ready && w->udp >= 0 && now >= w->next_ka) {
            unsigned char ka[2] = { 0x13, 0x37 };
            vudp_send(w, ka, 2);
            w->next_ka = now + 5000;
        }
        if (vs_key_at && now >= vs_key_at) {     /* самоповтор IDR: RTX всех его пакетов (urgent 1 - в долг поверх вспышки);
                                                  * задержка 60 мс: повтор не рвётся вместе с оригиналом, а SFU кэш и
                                                  * зритель успевают достроить ключевой до того, как он «протухнет».
                                                  * При заторе (лестница >0) НЕ повторяем: ключевой и так занимает
                                                  * канал на сотни мс, а дубль удваивает паузу, из-за которой кадры
                                                  * старятся и запрашивается ещё один IDR — цикл затора. */
            vs_key_at = 0;
            if (atomic_load(&vs_press_lvl) == 0)
                for (int i = 0; i < vs_key_n; i++) vs_rtx(w, (u16)(vs_key_seq + i));
        }
        if (live && now >= w->next_sr) {
            vs_rtcp_sr(w);
            w->next_sr = now + 1000;
            int step = vs_press_next(&vs_press_st, w->vnack, w->vsent);   /* доля NACK (потери на нашем аплинке) -> шаг лестницы */
            atomic_store(&vs_press_lvl, step);
            /* диагностика канала: сколько ретрансмиссий/запросов ключевого и насколько поздно уходят кадры */
            long long dn = w->vnack - vs_dbg_nack, dp = w->vpli - vs_dbg_pli, dr = w->vrtx_sent - vs_dbg_rtx;
            long long ds = w->vsent - vs_dbg_sent;
            long long tw = vs_rtcp_twcc - vs_dbg_twcc, rb = vs_rtcp_remb - vs_dbg_remb, ot = vs_rtcp_oth - vs_dbg_oth;
            long long lt = vs_late_drop - vs_dbg_late;
            vs_dbg_nack = w->vnack; vs_dbg_pli = w->vpli; vs_dbg_rtx = w->vrtx_sent; vs_dbg_sent = w->vsent;
            vs_dbg_twcc = vs_rtcp_twcc; vs_dbg_remb = vs_rtcp_remb; vs_dbg_oth = vs_rtcp_oth; vs_dbg_late = vs_late_drop;
            win_log("stream net: step=%d dnack=%lld dsend=%lld dpli=%lld drtx=%lld loss=%.1f%% twcc=%lld remb=%lld oth=%lld late=%lld age avg=%lld max=%lld n=%lld rate=%.0f left=%dKB remb_bps=%lld",
                    step, dn, ds, dp, dr, ds > 0 ? 100.0 * (double)dn / (double)ds : 0.0, tw, rb, ot, lt,
                    vs_age_n ? vs_age_sum / vs_age_n : 0, vs_age_max, vs_age_n,
                    vs_pace_rate(), (int)(vs_pace.left / 1024), atomic_load(&vs_remb_bps));
            vs_age_max = vs_age_sum = vs_age_n = 0;
        }
        if (w->session_ready && !w->dave) { vs_status(VS_FAILED, ui_tr("трансляция без сквозного шифрования невозможна")); break; }   /* GL-1 */
        /* Эфир стартует сразу по готовности канала, не дожидаясь зрителя: кодирование и счётчики идут,
         * в UI нет «ждём зрителей». Пакеты пойдут, как только появится ключ DAVE (группа создаётся
         * с первым зрителем) — иначе шифровать нечем. */
        if (w->session_ready && !started) { started = true; waiting = false; vs_status(VS_CONNECTED, NULL); }
        else if (!started && !waiting && w->session_ready && w->dave && !w->dave_on) { waiting = true; vs_status(VS_DAVE, NULL); }
        bool send_ready = w->session_ready && w->vssrc && w->dave && w->dave_on;
        if (send_ready && !live) {               /* ключ появился: старые кадры без опоры не шлём, начинаем с IDR */
            live = true;
            mutex_lock(VSt.mu);
            while (VSt.qn) { VSt.qn--; free(VSt.q[VSt.qn].p); }
            VSt.need_key = true;
            mutex_unlock(VSt.mu);
            share_request_idr();
        }
        /* звук трансляции вперёд кадров: не должен стоять за вспышкой IDR */
        for (;;) {
            u8 ap[sizeof vs_aq[0].p];
            int an;
            u32 ats;
            mutex_lock(VSt.mu);
            if (!vs_aqn) { mutex_unlock(VSt.mu); break; }
            an = vs_aq[0].n; ats = vs_aq[0].ts;
            memcpy(ap, vs_aq[0].p, (size_t)an);
            memmove(vs_aq, vs_aq + 1, (size_t)(vs_aqn - 1) * sizeof vs_aq[0]);
            vs_aqn--;
            mutex_unlock(VSt.mu);
            if (live) vs_send_audio(w, ap, an, ats);
            wipe(ap, sizeof ap);
        }
        /* кадры из очереди */
        for (;;) {
            mutex_lock(VSt.mu);
            if (!VSt.qn) { mutex_unlock(VSt.mu); break; }
            u8 *p = VSt.q[0].p;
            size_t pn = VSt.q[0].n;
            u32 ts = VSt.q[0].ts;
            bool key = VSt.q[0].key;
            i64 at = VSt.q[0].at;
            memmove(VSt.q, VSt.q + 1, (size_t)(VSt.qn - 1) * sizeof VSt.q[0]);
            VSt.qn--;
            mutex_unlock(VSt.mu);
            i64 age = now_ms() - at;             /* возраст кадра от кодера до начала отправки */
            if (live && !key && age > 250) {     /* кадр протух в пейсере: живой эфир важнее GOP.
                                                  * Чистим очередь и просим свежий IDR: 10 с отставания хуже
                                                  * короткой дыры до ключевого. */
                mutex_lock(VSt.mu);
                while (VSt.qn) { VSt.qn--; free(VSt.q[VSt.qn].p); }
                VSt.need_key = true;
                mutex_unlock(VSt.mu);
                free(p);
                share_request_idr();
                vs_late_drop++;
                continue;
            }
            if (live && VSt.need_key) {
                if (!key) { free(p); continue; }   /* после дыры P-кадры не декодируются — ждём IDR */
                VSt.need_key = false;
            }
            if (live) {
                vs_send_frame(w, p, pn, ts, key);
                age = now_ms() - at;             /* сколько кадр ждал кодер->провод, включая пейсер */
                vs_age_sum += age; vs_age_n++;
                if (age > vs_age_max) vs_age_max = age;
            }
            free(p);
        }
    }
out:
    plat_timer_hires(false);                     /* включали при входе */
    if (w->denc) daveEncryptorDestroy(w->denc);
    if (w->dave) daveSessionDestroy(w->dave);
    if (w->enc) EVP_CIPHER_CTX_free(w->enc);
    if (w->dec) EVP_CIPHER_CTX_free(w->dec);
    if (w->ws_wait) sockwait_free(w->ws_wait);
    if (w->udp_wait) sockwait_free(w->udp_wait);
    if (w->sx_wait) sockwait_free(w->sx_wait);
    if (w->ws) curl_easy_cleanup(w->ws);
    udp_close(w->udp);
    socks_close(&w->sx);
    buf_free(&w->in);
    if (w->ws_buf) { wipe(w->ws_buf, VW_WSBUF); free(w->ws_buf); }
    wipe(w->key, sizeof w->key);
    wipe(w->token, sizeof w->token);
    return 0;
}

/* снимок для --livetest: без токенов и ключей */
void voice_stream_info(VStreamInfo *o) {
    memset(o, 0, sizeof *o);
    for (int i = 0; i < 40; i++) o->ops[i] = atomic_load(&vs_ops[i]);
    VW *w = VSt.w;
    o->running = VSt.thr != NULL;
    if (!w || !VSt.thr) return;
    o->session_ready = w->session_ready;
    o->have_vssrc = w->vssrc != 0;
    o->dave = w->dave != NULL;
    o->dave_on = w->dave_on;
    o->dave_ver = w->dave_ver;
    o->udp = w->udp >= 0;
    o->packets = w->vsent;
    o->dave_ok = w->vdave_ok;
    o->pli = w->vpli;
    o->nack = w->vnack;
    o->rtx = w->vrtx_sent;
    o->dave_fail = w->vdave_fail;
    snprintf(o->host, sizeof o->host, "%s", w->host);
    o->port = w->vport;
    o->curl_rc = w->last_curl;
    o->ws_close = w->ws_close;
    mutex_lock(VSt.mu);
    o->queued = VSt.qn;
    mutex_unlock(VSt.mu);
}
void voice_stream_stop(void) {
    if (!VSt.thr) return;
    atomic_store(&VSt.stop, true);
    wake_signal(VSt.cmd);
    thread_join(VSt.thr);
    VSt.thr = NULL;
    if (VSt.w) { wipe(VSt.w, sizeof *VSt.w); free(VSt.w); VSt.w = NULL; }
    if (vs_hist) {                               /* история RTP/RTX (~335 КБ) — только на время эфира */
        wipe(vs_hist, VS_HIST * sizeof *vs_hist);
        free(vs_hist);
        vs_hist = NULL;
    }
    if (vs_nack_seen) {                          /* журнал NACK (~32 КБ) — только на время эфира */
        wipe(vs_nack_seen, 2048 * sizeof *vs_nack_seen);
        free(vs_nack_seen);
        vs_nack_seen = NULL;
    }
    mutex_lock(VSt.mu);
    for (int i = 0; i < VSt.qn; i++) free(VSt.q[i].p);
    VSt.qn = 0;
    if (vs_aq) {                                 /* звук трансляции (~20 КБ) — затереть и освободить */
        wipe(vs_aq, VS_AQ * sizeof *vs_aq);
        free(vs_aq);
        vs_aq = NULL;
    }
    vs_aqn = 0;
    mutex_unlock(VSt.mu);
    mem_trim_force();                            /* буферы потока, DAVE и кодеры освобождены — вернуть системе */
}

/* STREAM_SERVER_UPDATE: подключиться к серверу трансляции (главный поток) */
bool voice_stream_start(const char *endpoint, const char *token, const char *server_id, u64 channel_id, char *err, size_t errn) {
    if (O.demo) return false;                   /* демо и selftest: сети нет */
    voice_stream_stop();
    if (!VSt.mu) { VSt.mu = mutex_new(); VSt.cmd = wake_new(); VSt.pace_wk = wake_new(); }
    VW *w = xcalloc(1, sizeof *w);
    w->stream = true;
    w->stopf = &VSt.stop;
    char *e = NULL;
    unsigned long long sid = server_id ? strtoull(server_id, &e, 10) : 0;
    bool safe = sid && e && !*e && token && *token && strlen(token) < sizeof w->token && V.session[0];
    for (const char *c = token; safe && *c; c++) safe = (*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || *c == '.' || *c == '_' || *c == '-';
    if (!safe || !host_ok(endpoint, w->host, sizeof w->host)) {
        free(w);
        snprintf(err, errn, "%s", ui_tr("неверные данные сервера трансляции"));
        return false;
    }
    /* VLESS — как у звонка: только через туннель */
    VlessState vl = vless_state();
    if (vl != VL_OFF) {
        const char *u = vless_proxy_url();
        int sport = 0;
        if (vl != VL_UP || !u || strlen(u) >= sizeof w->proxy ||
            !vless_socks(w->sx_ip, sizeof w->sx_ip, &sport, w->sx_user, sizeof w->sx_user, w->sx_pass, sizeof w->sx_pass)) {
            wipe(w, sizeof *w);
            free(w);
            snprintf(err, errn, "%s", ui_tr("VLESS: туннель не работает - трансляция не подключена"));
            return false;
        }
        snprintf(w->proxy, sizeof w->proxy, "%s", u);
        w->sx_port = sport;
        w->via_socks = true;
    }
    {   /* порт из endpoint ("host:port"); у трансляции он может быть не 443 */
        const char *pc = strchr(endpoint, ':');
        int port = pc ? atoi(pc + 1) : 0;
        w->vport = port > 0 && port < 65536 ? port : 0;
    }
    ep_path(endpoint, w->path, sizeof w->path);   /* маршрут из endpoint (новые узлы) */
    win_log("stream: endpoint raw=%s host=%s port=%d path=%s", endpoint, w->host, w->vport, w->path[0] ? w->path : "-");
    w->server_id = sid;
    /* группа DAVE трансляции — не канал звонка, а rtc_server_id - 1 (так у Discord-RE/Discord-video-stream:
     * StreamConnection.daveChannelId = BigInt(serverId) - 1n); живой прогон 2: с каналом звонка welcome не применялся */
    (void)channel_id;
    w->channel_id = (u64)sid - 1;
    w->me = S.me_id;
    snprintf(w->session, sizeof w->session, "%s", V.session);
    snprintf(w->token, sizeof w->token, "%s", token);
    atomic_store(&VSt.stop, false);
    VSt.w = w;
    VSt.thr = thread_start(stream_thread, w);
    if (!VSt.thr) { wipe(w, sizeof *w); free(w); VSt.w = NULL; snprintf(err, errn, "%s", ui_tr("не удалось запустить поток")); return false; }
    return true;
}

/* кадр кодера (поток захвата дизайнера): копия в очередь; переполнение — старый не ключевой кадр выбрасывается */
void voice_stream_frame(const u8 *annexb, size_t n, bool keyframe, u32 ts90k) {
    if (!VSt.thr || !n || n > (8u << 20)) return;
    u8 *c = malloc(n);
    if (!c) return;
    memcpy(c, annexb, n);
    mutex_lock(VSt.mu);
    if (VSt.need_key && !keyframe) {              /* очередь протухла: P-кадры этой цепи уже не нужны */
        mutex_unlock(VSt.mu);
        free(c);
        return;
    }
    if (VSt.qn == VS_QMAX) {
        int drop = 0;
        for (int i = 0; i < VSt.qn; i++) if (!VSt.q[i].key) { drop = i; break; }
        free(VSt.q[drop].p);
        memmove(VSt.q + drop, VSt.q + drop + 1, (size_t)(VSt.qn - drop - 1) * sizeof VSt.q[0]);
        VSt.qn--;
    }
    VSt.q[VSt.qn].p = c;
    VSt.q[VSt.qn].n = n;
    VSt.q[VSt.qn].key = keyframe;
    VSt.q[VSt.qn].ts = ts90k;
    VSt.q[VSt.qn].at = now_ms();
    VSt.qn++;
    mutex_unlock(VSt.mu);
    wake_signal(VSt.cmd);
}

/* Очередь пейсера: сколько кадров ждут отправки. Бэкпрешер для share-лупа: лучше не кодировать кадр вовсе
 * (некодированный кадр дыры не оставляет - ссылка кодера == последний отправленный), чем выбросить уже
 * закодированный из середины GOP - у зрителя тогда дыра и каша до IDR. */
int voice_stream_queued(void) {
    if (!VSt.thr) return 0;                      /* нет потока - очередь пуста (и mu ещё не создан) */
    mutex_lock(VSt.mu);
    int q = VSt.qn;
    mutex_unlock(VSt.mu);
    return q;
}

/* selftest: SPS minih264 (без VUI) -> с VUI (bitstream_restriction); повторно — без изменений (VUI уже есть) */
/* ======================= зритель чужой трансляции =======================
 * Тот же голосовой шлюз сервера трансляции (identify с server_id = rtc_server_id, video:true), DAVE в группе
 * rtc_server_id - 1, op 15 any:100. Сервер присылает op 12 со SSRC звука и видео автора. Звук (Opus, PT 120)
 * идёт тем же путём, что голос звонка: on_rtp -> DAVE -> декодер источника -> микшер -> своё устройство вывода.
 * Видео (этап 2): ниже, wv_* — сборка кадра, DAVE, декодер, растр окна. Всё живёт, пока открыт просмотр; при
 * закрытии — затирается и освобождается. */
static struct {
    PlatThread *thr;
    atomic_bool stop;
    PlatWake *cmd;
    VW *w;
    atomic_llong apk, vpk;
    PlatMutex *smu;                              /* счётчики видео (vs) */
    GoVideoStats vs;
    atomic_size_t lbytes;                        /* сборщик + буфер кадра после DAVE */
    atomic_bool want_wide;                       /* откат: главный поток переподключит с широким набором кодеков */
    atomic_bool want_rewatch;                    /* автор молчит по PLI: главный поток переподключит тем же набором */
    atomic_llong last_rw;                        /* когда просили переподключение (троттлинг 45 с между просьбами) */
    atomic_bool outside;                         /* пришёл видеопоток с PT вне объявленного набора */
} VWa;
/* счётчики видео: 0 собран, 1 выброшен, 2 показан, 3 DAVE, 4 декодер, 5 PLI, 6 «не поддерживается», 7 очередь переполнена */
static void vw_stat(VW *w, int k) {
    if (!VWa.smu) return;
    mutex_lock(VWa.smu);
    GoVideoStats *v = &VWa.vs;
    switch (k) {
    case 0: v->frames++; break;
    case 1: v->lost++; break;
    case 2: v->shown++; break;
    case 3: v->dave_fail++; break;
    case 4: v->dec_err++; break;
    case 5: v->pli++; break;
    case 6: v->unsupported = true; break;
    case 7: v->qfull++; break;
    default: break;
    }
    if (w) v->e2ee = w->dave != NULL;           /* NULL — из потока декодера */
    mutex_unlock(VWa.smu);
}
static void vw_size(int fw, int fh) {
    if (!VWa.smu) return;
    mutex_lock(VWa.smu);
    VWa.vs.w = fw; VWa.vs.h = fh; VWa.vs.unsupported = false;
    mutex_unlock(VWa.smu);
}
/* ---------- видео зрителя ----------
 * RTP видео (PT по кодеку: H264 105, VP8 107, H265 103, VP9 109, AV1 101; RTX = PT кодека + 1 - починка дыр) по SSRC автора ->
 * транспортный AES-GCM rtpsize -> кольцо джиттер-буфера (дыра: NACK сразу и раз в 200 мс, ждём RTX до 250 мс,
 * при ровной сети задержки нет) -> сборщик кадра своего кодека (golive.c) -> DAVE (дешифратор автора, VIDEO; при
 * сессии E2EE кадр без ключа не показывается) -> очередь (до VQ кадров) -> ПОТОК ДЕКОДЕРА (wv_dec_thread:
 * libavcodec/dav1d, однопоточно) -> gvid_put_pic (растр окна, <= 15 к/с). watch_thread (и микшер звука) декодер
 * не ждёт. Отстаём: в очереди > 1 — неопорные кадры пропускаются (AVDISCARD_NONREF); переполнение — самый
 * старый кадр вытеснен (живая задержка ограничена), показ продолжается, PLI на починку ссылок. Кодек сменился
 * (другой PT) — новый сборщик и декодер. Область видео скрыта
 * или окна нет — поток декодера остановлен, декодер и буферы освобождены (до нуля), кадры только считаются. */
/* Глубина очереди декодера: 60 к/с — кадр каждые 16.7 мс, а первый кадр после холодного старта декодера
 * (1440p: контекст, буферы) либо просадка на ключевом заполняли очередь. Переполнение вытесняет старый кадр
 * (см. wv_enqueue) — раньше очередь сбрасывалась и показ зависал до ключевого автора (GOP ~100 с).
 * 24 (вместо 10): вытеснение рвёт ссылки до IDR (GOP ~100 с) — «толстые пиксели» на экране; 41 вытеснение
 * за сессию при глубине 10. Запас в 0.4 с достижим только при устойчивой отсталости декодера. */
#define VQ 24
/* джиттер-буфер приёма (принцип оригинального клиента): пакеты ложатся в кольцо по своему номеру; голове -
 * сразу в сборщик; при дыре - NACK сразу и раз в 200 мс, ждём RTX до WV_HOLD_MS, потом дыра пропускается.
 * При ровной сети кольцо НЕ добавляет задержки вовсе. WV_RING - степень двойки (индексация по модулю). */
#define WV_RING 256
#define WV_HOLD_MS 250
typedef struct { u8 *p; u16 n; u16 seq; u32 ts; bool mark; i64 at; } WVqPk;
void win_log(const char *fmt, ...);              /* plat_win.c: журнал окна (включается winlog.flag рядом с exe) */
struct WVid {
    H264Asm *as;
    int codec;                                   /* кодек сборщика (VC_*) */
    DAVEDecryptorHandle dd;
    u64 dd_user;                                 /* для кого поставлен ключ */
    u8 *pl; size_t plcap;                        /* кадр после DAVE */
    u32 ssrc;
    bool need_idr, unsup;
    i64 next_pli;
    int pli_wait;                               /* пауза между PLI, мс: растёт, пока ключевой кадр не приходит */
    i64 idr_since;                               /* с каких пор need_idr подряд (0 — не застряли): самопочинка видео-пути */
    i64 need_since;                              /* с каких пор need_idr непрерывно (для переподключения, если автор не отдаёт IDR) */
    /* поток декодера */
    PlatThread *thr;
    PlatMutex *mu;
    PlatWake *wk;
    atomic_bool stop;
    struct { u8 *p; size_t n; bool key; int codec; } q[VQ];
    int qn;
    atomic_int fb;                               /* от декодера: 1 — ошибка (нужен ключевой), 2 — не поддерживается */
    atomic_int derr;                             /* декодер сообщал ошибку с прошлого разбора: heal перезапустит его */
    atomic_size_t qbytes;
    /* кольцо джиттер-буфера приёма: ожидающие своего хода пакеты */
    bool head_set;                               /* голова проставлена (первый пакет потока) */
    u16 head;                                    /* следующий ожидаемый seq */
    i64 nack_last;                               /* последний отправленный NACK (троттлинг 100/200 мс) */
    int hold;                                    /* пауза на дыру, мс: растёт при потерях (RTX успевает), падает в тишине */
    i64 lost_t;                                  /* последняя потеря (для спада паузы) */
    bool hi_set; u16 hi_seen;                    /* диагностика: максимум принятого seq (события дыр) */
    WVqPk *ring[WV_RING];                        /* NULL — слот пуст */
};
/* need_idr = true с журналом причины при переходе: кто увёл показ в ожидание ключевого кадра */
static void wv_need(struct WVid *v, const char *why) {
    if (!v->need_idr) { win_log("wv need why=%s", why); v->need_since = now_ms(); }
    v->need_idr = true;
}
static void wv_pli(VW *w) {
    struct WVid *v = w->wv;
    i64 now = now_ms();
    if (!v || !w->wvssrc || w->udp < 0 || !w->session_ready || now < v->next_pli) return;
    if (w->dave && !w->dave_on) return;            /* ключей группы ещё нет — ключевой кадр всё равно не расшифровать */
    /* Повторные PLI без ответа — всё реже (500→1000→2000→4000 мс): лестница кодера автора давится на
     * NACK+PLI зрителя, а шквал PLI раз в 500 мс сам по себе роняет качество у 720p-авторов. */
    int wait = v->pli_wait ? v->pli_wait : 500;
    v->pli_wait = wait >= 4000 ? 4000 : wait * 2;
    v->next_pli = now + wait;
    /* RTCP PSFB (PT 206) FMT 1 PLI: заголовок 8 Б (V=2|FMT, PT, длина 2, SSRC отправителя) открыт (AAD),
     * SSRC источника 4 Б шифруется; хвост — тег 16 Б и суффикс nonce 4 Б, как vs_rtcp_sr у автора */
    unsigned char pkt[8 + 4 + 20], body[4];
    pkt[0] = 0x81; pkt[1] = 206; pkt[2] = 0; pkt[3] = 2;
    pkt[4] = (unsigned char)(w->ssrc >> 24); pkt[5] = (unsigned char)(w->ssrc >> 16);
    pkt[6] = (unsigned char)(w->ssrc >> 8); pkt[7] = (unsigned char)w->ssrc;
    body[0] = (unsigned char)(w->wvssrc >> 24); body[1] = (unsigned char)(w->wvssrc >> 16);
    body[2] = (unsigned char)(w->wvssrc >> 8); body[3] = (unsigned char)w->wvssrc;
    unsigned char iv[12] = {0}, tag[16];
    w->nonce++;
    iv[0] = (unsigned char)(w->nonce >> 24); iv[1] = (unsigned char)(w->nonce >> 16);
    iv[2] = (unsigned char)(w->nonce >> 8); iv[3] = (unsigned char)w->nonce;
    if (!gcm(w->enc, true, w->key, iv, pkt, 8, body, 4, pkt + 8, tag)) return;
    memcpy(pkt + 12, tag, 16);
    memcpy(pkt + 28, iv, 4);
    vudp_send(w, pkt, sizeof pkt);
    win_log("wv pli ssrc=%u wait=%d", (unsigned)w->wvssrc, wait);
    vw_stat(w, 5);
}
static void wv_ratchet(VW *w) {
    struct WVid *v = w->wv;
    if (!v || !w->dave || !w->wuser) return;
    if (!v->dd) v->dd = daveDecryptorCreate();
    if (!v->dd) return;
    char u[24];
    snprintf(u, sizeof u, "%llu", (unsigned long long)w->wuser);
    DAVEKeyRatchetHandle r = daveSessionGetKeyRatchet(w->dave, u);
    if (r) { daveDecryptorTransitionToKeyRatchet(v->dd, r); daveKeyRatchetDestroy(r); v->dd_user = w->wuser; }
}

/* ---------- кольцо приёма, NACK и RTX (починка дыр, как у оригинального клиента) ---------- */
static void wv_frame(VW *w, const u8 *f, size_t n, bool idr, bool sps);   /* ниже: кадр в DAVE и декодер */
/* generic NACK (PT 205 FMT 1): пары PID+BLP на подряд потерянные [first..first+cnt); шифрование как у PLI:
 * заголовок 8 Б открыт (AAD), тело шифруется, хвост - тег 16 Б и суффикс nonce 4 Б */
static void wv_nack(VW *w, u16 first, int cnt) {
    struct WVid *v = w->wv;
    if (!v || !w->wvssrc || w->udp < 0 || !w->session_ready || cnt <= 0) return;
    if (w->dave && !w->dave_on) return;
    /* просим ТОЛЬКО отсутствующие в кольце: слепой NACK на весь диапазон перезапрашивал пакеты,
     * которые уже пришли (каждый пакет во время удержания дыры заново просил десятки соседей) -
     * SFU заваливал нас RTX (~190 пак/с), тот теснил свежие медиа - новые дыры, новые NACK, цикл */
    u16 pid[16], blp[16];
    int np = 0;
    for (int k = 0; k < cnt; k++) {
        u16 s = (u16)(first + k);
        if (v->ring[s & (WV_RING - 1)]) continue;                /* пакет есть - не просим */
        if (np && (u16)(s - pid[np - 1]) <= 16) blp[np - 1] |= (u16)(1 << ((u16)(s - pid[np - 1]) - 1));
        else if (np < 16) { pid[np] = s; blp[np] = 0; np++; }
        else break;
    }
    if (!np) return;
    unsigned char pkt[8 + 4 + 64 + 20], body[4 + 64];
    int bn = 0;
    body[bn++] = (unsigned char)(w->wvssrc >> 24); body[bn++] = (unsigned char)(w->wvssrc >> 16);
    body[bn++] = (unsigned char)(w->wvssrc >> 8); body[bn++] = (unsigned char)w->wvssrc;
    for (int c = 0; c < np; c++) {
        body[bn++] = (unsigned char)(pid[c] >> 8); body[bn++] = (unsigned char)pid[c];
        body[bn++] = (unsigned char)(blp[c] >> 8); body[bn++] = (unsigned char)blp[c];
    }
    pkt[0] = 0x81; pkt[1] = 205;
    pkt[2] = (unsigned char)(((8 + bn) / 4 - 1) >> 8); pkt[3] = (unsigned char)((8 + bn) / 4 - 1);
    pkt[4] = (unsigned char)(w->ssrc >> 24); pkt[5] = (unsigned char)(w->ssrc >> 16);
    pkt[6] = (unsigned char)(w->ssrc >> 8); pkt[7] = (unsigned char)w->ssrc;
    unsigned char iv[12] = {0}, tag[16];
    w->nonce++;
    iv[0] = (unsigned char)(w->nonce >> 24); iv[1] = (unsigned char)(w->nonce >> 16);
    iv[2] = (unsigned char)(w->nonce >> 8); iv[3] = (unsigned char)w->nonce;
    if (!gcm(w->enc, true, w->key, iv, pkt, 8, body, bn, pkt + 8, tag)) return;
    memcpy(pkt + 8 + bn, tag, 16);
    memcpy(pkt + 8 + bn + 16, iv, 4);
    vudp_send(w, pkt, (size_t)(8 + bn + 20));
}

/* ---------- TWCC (RTCP 205 FMT 15): фидбек против зажима битрейта ----------
 * Зритель молчал по transport-cc — send-side GCC у SFU через ~10 с зажимал нашу ногу до ~1 Мбит/с
 * (сеть и приём при этом идеальны). Теперь из watch-лупа раз в WVTW_PERIOD шлём фидбек по окну
 * [next_base, top): собираем (транспортный seq, время прибытия) ВСЕХ пакетов видеосокета —
 * счётчик общий на транспорт (медиа + RTX + аудио), непreported GCC считает потерянными.
 * ID расширения transport-cc из провода не достать (тело one-byte ext шифруется) — автодетект
 * за ~128 пакетов: значения счётчика плотные (разброс окна ~ числу пакетов) и монотонные,
 * у abs-send-time разброс в сотни раз больше; константные id (mid/rid/rotation) отсекаются
 * нижней границей разброса. Тело фидбека: ВСЕ status-чанки, потом ВСЕ дельты (как у libwebrtc).
 * Диагностика — win_log (winlog.flag рядом с exe; объявление выше, перед struct WVid). */
#define WVTW_RING 512                           /* кольцо (seq, время прибытия); степень двойки */
#define WVTW_CAP 448                            /* максимум статусов в одном фидбеке */
#define WVTW_PERIOD 50                          /* период фидбека, мс (у Discord 20 фидбеков/с) */
#define WVTW_BODYMAX (12 + (WVTW_CAP + 6) / 7 * 2 + WVTW_CAP * 2 + 4)
struct WVTw {
    u16 seq[WVTW_RING]; i64 at[WVTW_RING];      /* слот = seq & (WVTW_RING-1) */
    u16 len[WVTW_RING];                         /* диагностика: байты пакета (битрейт ноги в логе) */
    i64 last_ext;                               /* последний развёрнутый транспортный seq */
    i64 top, next_base;                         /* неотправленное окно [next_base, top) */
    bool any;                                   /* первый пакет принят */
    u32 mssrc;                                  /* media ssrc фидбека, пока не пришёл op 12 */
    u32 fb_count;                               /* номер фидбек-пакета (по кругу) */
    u32 ing_n;                                  /* лог: сколько пакетов ингестнуто */
    int bad;                                    /* подряд фидбеков без единого принятого */
    bool off;                                   /* фидбек отключён (статусы пустые — детект промахнулся) */
    i64 next_send;
    int id;                                     /* найденный id расширения (0 — не найден) */
    u32 seen[16], plus1[16], mono[16], total;   /* статистика кандидатов по id */
    u16 prev[16], vmin[16], vmax[16];
    /* диагностика окна фидбека: что реально видит GCC на сервере */
    int dbg_sat, dbg_gap, dbg_drop;             /* дельты >63.75мс; разрывы >32мс; выкинуто из окна */
    i64 dbg_maxd, dbg_sumd;                     /* макс дельта и сумма (мс) */
};
/* кандидат значения: элемент из >= 2 байт данных, младшие 16 бит (как читает libwebrtc) */
static void wv_twcc_detect(struct WVTw *t, int id, u16 v) {
    if (t->seen[id]) {
        u16 d = (u16)(v - t->prev[id]);
        if (d <= 64) t->mono[id]++;
        if (d == 1) t->plus1[id]++;
    } else { t->vmin[id] = v; t->vmax[id] = v; }
    if (v < t->vmin[id]) t->vmin[id] = v;
    if (v > t->vmax[id]) t->vmax[id] = v;
    t->prev[id] = v; t->seen[id]++;
    if (++t->total < 128 || t->id) return;
    int best = 0;
    for (int c = 1; c < 15; c++) {
        int rng = (int)(t->vmax[c] - t->vmin[c]);
        if (rng < 0) rng += 65536;               /* значения прошли через 16 бит */
        /* Шаг ровно +1 обязателен (plus1 >= половины): без него выигрывало чужое поле с rng~seen
         * (метка времени/счётчик кадров, plus1=0) — окно фидбека сообщало серверу ~97% потерь
         * (n=91 recv=2), GCC ронял битрейт автора: «качество падает, толстые пиксели». */
        if (t->seen[c] >= 48 && t->mono[c] * 10 >= t->seen[c] * 8
            && t->plus1[c] * 2 >= t->seen[c]
            && rng + 16 >= (int)t->seen[c]       /* счётчик растёт ~1 за пакет: константные id мимо */
            && rng <= (int)(t->seen[c] * 2 + 16)
            && (best == 0 || t->plus1[c] > t->plus1[best]
                || (t->plus1[c] == t->plus1[best] && t->seen[c] > t->seen[best]))) best = c;
    }
    t->id = best;
    win_log("twcc detect: id=%d total=%u", best, t->total);
    for (int c = 1; c < 15; c++)
        if (t->seen[c]) {
            int rg = (int)(t->vmax[c] - t->vmin[c]);
            if (rg < 0) rg += 65536;
            win_log("  cand %d: seen=%u mono=%u plus1=%u rng=%d", c, t->seen[c], t->mono[c], t->plus1[c], rg);
        }
}
static void wv_twcc_ingest(struct WVTw *t, u16 seq, i64 at, u32 ssrc, int plen) {
    if (!t->any) { t->any = true; t->last_ext = seq; t->next_base = seq; }
    i64 e;
    int d = (int)(u16)(seq - (u16)t->last_ext);
    if (d < 32768 && d > WVTW_RING) {            /* ФОРВАРД-скачок шире окна: счётчик пересоздан или поток
                                                  * долго не шёл - дыру потерями не считать */
        t->last_ext = seq; t->next_base = seq; t->top = seq; e = seq;
        t->off = false; t->bad = 0;
        win_log("twcc bigjump d=%d seq=%u", d, seq);
    }
    else if (d < 32768) { t->last_ext += d; e = t->last_ext; }
    else if (d >= 65536 - WVTW_RING) {           /* пакет опоздал меньше окна (RTX/реордер):
                                                  * своё место в окне, окно НЕ сбрасывать */
        e = t->last_ext - (65536 - d);
    }
    else {                                       /* позади шире окна: счётчик начался заново (поток пересоздан) */
        t->last_ext = seq; t->next_base = seq; t->top = seq; e = seq;
        t->off = false; t->bad = 0;
        win_log("twcc restart d=%d seq=%u", d, seq);
    }
    if (e >= t->top) t->top = e + 1;
    if (e >= t->next_base && e < t->next_base + WVTW_RING) {
        int slot = (int)(seq & (WVTW_RING - 1));
        t->seq[slot] = seq; t->at[slot] = at; t->len[slot] = (u16)plen;    /* поздние приходы обновляют время прибытия */
    }
    if (!t->mssrc) t->mssrc = ssrc;
    if (++t->ing_n <= 24 || (t->ing_n & 511) == 1)
        win_log("twcc ing %u ssrc=%u seq=%u e=%d", t->ing_n, ssrc, seq, (int)e);
}
static void wv_twcc_rx(VW *w, const unsigned char *plain, int ext_bytes, u32 ssrc, int plen) {   /* после расшифровки ext */
    struct WVTw *t = w->tw;
    if (!t || ext_bytes <= 0) return;
    int i = 0;
    while (i < ext_bytes) {
        int id = plain[i] >> 4;
        if (id == 0) { i++; continue; }          /* паддинг */
        if (id == 15) break;                     /* дальше только паддинг */
        int ln = (plain[i] & 0x0F) + 1;          /* байт данных элемента */
        if (i + 1 + ln > ext_bytes) break;
        if (ln >= 2) {
            u16 v = (u16)(plain[i + ln - 1] << 8 | plain[i + ln]);
            if (t->id) { if (id == t->id) wv_twcc_ingest(t, v, now_ms(), ssrc, plen); }
            else wv_twcc_detect(t, id, v);
        }
        i += 1 + ln;
    }
}
static void wv_twcc_send(VW *w) {                /* шифрование как у PLI/NACK: AAD 8 Б, тег 16 Б, nonce-суффикс */
    struct WVTw *t = w->tw;
    if (!t || w->udp < 0 || !w->session_ready || t->off) return;
    if (t->top - t->next_base > WVTW_RING) t->next_base = t->top - WVTW_RING;
    t->dbg_drop = 0;
    if (t->top - t->next_base > WVTW_CAP) { t->dbg_drop = (int)((t->top - t->next_base) - WVTW_CAP); t->next_base = t->top - WVTW_CAP; }
    int n = (int)(t->top - t->next_base);
    if (n <= 0) return;
    u32 mssrc = w->wvssrc ? w->wvssrc : t->mssrc;
    if (!mssrc) { win_log("twcc send: нет mssrc, окно сброшено"); t->next_base = t->top; return; }
    u8 sym[WVTW_CAP]; u16 d4[WVTW_CAP];          /* 0 — не пришёл, 1 — дельта до 63.75 мс, 2 — большая */
    i64 ref_at = 0, prev_at = 0;
    bool have_ref = false;
    int recv = 0;
    long recv_bytes = 0;
    t->dbg_sat = 0; t->dbg_gap = 0; t->dbg_maxd = 0; t->dbg_sumd = 0;
    for (int e = 0; e < n; e++) {
        i64 cur = t->next_base + e;
        int slot = (int)(cur & (WVTW_RING - 1));
        if (t->seq[slot] != (u16)cur) { sym[e] = 0; continue; }
        recv++;
        recv_bytes += t->len[slot];
        i64 at = t->at[slot], dms;
        if (!have_ref) { ref_at = at; dms = at - ((ref_at >> 6) << 6); }   /* ref: прибытие первого, вниз до 64 мс */
        else dms = at - prev_at;
        i64 v = dms < 0 ? 0 : dms * 4;           /* единицы 0.25 мс */
        if (v > 65535) v = 65535;
        if (v <= 255) { sym[e] = 1; d4[e] = (u16)v; }
        else { sym[e] = 2; d4[e] = (u16)v; }
        if (dms > t->dbg_maxd) t->dbg_maxd = dms;
        t->dbg_sumd += dms;
        if (v > 255) t->dbg_sat++;
        if (dms > 32) t->dbg_gap++;
        prev_at = at; have_ref = true;
    }
    if (!have_ref) { t->next_base = t->top; return; }
    unsigned char body[WVTW_BODYMAX], pkt[8 + WVTW_BODYMAX + 20];
    int bn = 0;
    body[bn++] = (unsigned char)(mssrc >> 24); body[bn++] = (unsigned char)(mssrc >> 16);
    body[bn++] = (unsigned char)(mssrc >> 8); body[bn++] = (unsigned char)mssrc;
    u16 base_seq = (u16)t->next_base;
    body[bn++] = (unsigned char)(base_seq >> 8); body[bn++] = (unsigned char)base_seq;
    body[bn++] = (unsigned char)(n >> 8); body[bn++] = (unsigned char)n;
    u32 reft = (u32)((ref_at >> 6) & 0xFFFFFF);
    body[bn++] = (unsigned char)(reft >> 16); body[bn++] = (unsigned char)(reft >> 8); body[bn++] = (unsigned char)reft;
    body[bn++] = (unsigned char)t->fb_count;
    for (int s = 0; s < n; s += 7) {             /* ВСЕ status-чанки, потом все дельты — формат libwebrtc */
        int g = n - s < 7 ? n - s : 7;
        u16 chunk = 0x4000;                      /* T=0, S=1 (vector): 7 слотов по 2 бита, лишние слоты = 0 */
        for (int j = 0; j < g; j++) chunk |= (u16)(sym[s + j] << (12 - 2 * j));
        body[bn++] = (unsigned char)(chunk >> 8); body[bn++] = (unsigned char)chunk;
    }
    for (int e = 0; e < n; e++) {
        if (!sym[e]) continue;
        if (sym[e] == 1) body[bn++] = (unsigned char)d4[e];
        else { body[bn++] = (unsigned char)(d4[e] >> 8); body[bn++] = (unsigned char)d4[e]; }
    }
    while (bn & 3) body[bn++] = 0;               /* RTCP кратен 4: хвост парсер после n статусов и дельт не читает */
    /* журнал окна — троттлинг: раз в 64 фидбека (~3 с) либо всегда при аномалии окна */
    if (t->fb_count % 64 == 0 || t->dbg_drop > 0 || (n > 0 && recv == 0) || t->dbg_sat > 4 || t->dbg_gap > 8)
        win_log("twcc send: n=%d recv=%d rKBps=%d base=%u top=%u fc=%u mssrc=%u bn=%d maxd=%lld avg=%lld big=%d gap=%d drop=%d", n, recv,
            (int)(recv_bytes * 10 / 1024),
            (unsigned)base_seq, (unsigned)(u16)t->top, t->fb_count, mssrc, bn,
            (long long)t->dbg_maxd, (long long)(recv ? t->dbg_sumd / recv : 0), t->dbg_sat, t->dbg_gap, t->dbg_drop);
    if (recv == 0) {
        if (++t->bad >= 40) { t->off = true; win_log("twcc off: 40 фидбеков подряд без принятых"); }
    } else t->bad = 0;
    pkt[0] = 0x8F; pkt[1] = 205;                 /* RTPFB FMT 15 */
    u32 L = (u32)((8 + bn) / 4 - 1);
    pkt[2] = (unsigned char)(L >> 8); pkt[3] = (unsigned char)L;
    pkt[4] = (unsigned char)(w->ssrc >> 24); pkt[5] = (unsigned char)(w->ssrc >> 16);
    pkt[6] = (unsigned char)(w->ssrc >> 8); pkt[7] = (unsigned char)w->ssrc;
    unsigned char iv[12] = {0}, tag[16];
    w->nonce++;
    iv[0] = (unsigned char)(w->nonce >> 24); iv[1] = (unsigned char)(w->nonce >> 16);
    iv[2] = (unsigned char)(w->nonce >> 8); iv[3] = (unsigned char)w->nonce;
    if (!gcm(w->enc, true, w->key, iv, pkt, 8, body, bn, pkt + 8, tag)) return;
    memcpy(pkt + 8 + bn, tag, 16);
    memcpy(pkt + 8 + bn + 16, iv, 4);
    vudp_send(w, pkt, (size_t)(8 + bn + 20));
    t->fb_count++;
    t->next_base = t->top;
}
static void wvq_free_slot(struct WVid *v, int i) {
    if (v->ring[i]) { free(v->ring[i]->p); free(v->ring[i]); v->ring[i] = NULL; }
}
static void wvq_free_all(struct WVid *v) {       /* кольцо и «голова» - заново (новый поток/скрытие) */
    for (int i = 0; i < WV_RING; i++) wvq_free_slot(v, i);
    v->head_set = false;
}
static void wv_assemble(VW *w, u16 seq, u32 ts, bool marker, const u8 *p, size_t pn) {
    struct WVid *v = w->wv;
    if (!v || !v->as) return;
    int r = h264_asm_push(v->as, seq, ts, marker, p, pn);
    if (r & H264A_LOST) {
        static i64 ls;                           /* диагностика: потерянный кадр - триггер PLI */
        if (++ls <= 20 || ls % 32 == 0) win_log("wv LOST ls=%lld hold=%d", (long long)ls, v->hold);
        vw_stat(w, 1); wv_need(v, "lost"); wv_pli(w);
        /* потери валятся серией: паузу на дыру удлиняем (до 600 мс), чтобы RTX успел - меньше фризов до IDR;
         * тишина 3 с - пауза обратно к базе */
        v->hold = v->hold < 600 ? v->hold + 100 : 600;
        v->lost_t = now_ms();
    }
    if (r & H264A_FRAME) {
        size_t fn = 0;
        bool idr = false, sps = false;
        const u8 *f = h264_asm_frame(v->as, &fn, &idr, &sps);
        vw_stat(w, 0);
        wv_frame(w, f, fn, idr, sps);
    }
}
/* выдача кольца: голова есть - сразу в сборщик; голова потеряна - ждём ближайший занятый слот
 * WV_HOLD_MS (RTX успевает доехать), шлём NACK, потом дыру пропускаем - сборщик получит, что есть */
static void wv_drain(VW *w, i64 now) {
    struct WVid *v = w->wv;
    if (!v || !v->head_set) return;
    if (v->hold > WV_HOLD_MS && now - v->lost_t > 3000) v->hold = WV_HOLD_MS;   /* тишина - пауза к базе */
    for (;;) {
        int hi = v->head & (WV_RING - 1);
        WVqPk *s = v->ring[hi];
        if (s) {
            wv_assemble(w, s->seq, s->ts, s->mark, s->p, s->n);
            wvq_free_slot(v, hi);
            v->head = (u16)(v->head + 1);
            continue;
        }
        int i = 1;
        for (; i < WV_RING; i++) if (v->ring[(u16)(v->head + i) & (WV_RING - 1)]) break;
        if (i >= WV_RING) break;                 /* впереди пусто: поток молчит - голову не двигаем */
        WVqPk *q = v->ring[(u16)(v->head + i) & (WV_RING - 1)];
        if (now - q->at < v->hold) break;        /* дыре даём время на RTX */
        if (now - v->nack_last >= 200) { v->nack_last = now; wv_nack(w, v->head, i); }   /* напомнить */
        { static i64 sk;                         /* диагностика: отдаём дыру потерей */
          if (++sk <= 30 || sk % 64 == 0) win_log("wv skip head=%u n=%d sk=%lld", (unsigned)v->head, i, (long long)sk); }
        v->head = (u16)(v->head + i);
    }
}
static void wv_ingest(VW *w, u16 seq, u32 ts, bool marker, const u8 *p, int n) {
    struct WVid *v = w->wv;
    if (!v || !v->as || n <= 0) return;
    if (v->hi_set) {                             /* диагностика: дыра у границы принятого */
        u16 gd = (u16)(seq - v->hi_seen);
        if (gd > 1 && gd < 32768)
            win_log("wv hole hi=%u seq=%u miss=%u", (unsigned)v->hi_seen, (unsigned)seq, (unsigned)(gd - 1));
    }
    if (!v->hi_set || (u16)(seq - v->hi_seen) < 32768) { v->hi_seen = seq; v->hi_set = true; }
    if (!v->head_set) {
        v->head_set = true; v->head = (u16)(seq + 1); v->nack_last = 0;
        wv_assemble(w, seq, ts, marker, p, (size_t)n);
        return;
    }
    u16 d = (u16)(seq - v->head);
    if (d >= 32768) return;                      /* позади головы: поздний дубль */
    if (d >= WV_RING) {                          /* дыра шире кольца: ждать бессмысленно - начинаем заново */
        win_log("wv bigjump head=%u seq=%u d=%u", (unsigned)v->head, (unsigned)seq, (unsigned)d);
        wvq_free_all(v);
        v->head_set = true; v->head = (u16)(seq + 1);
        wv_assemble(w, seq, ts, marker, p, (size_t)n);
        return;
    }
    int i = seq & (WV_RING - 1);
    if (v->ring[i]) return;                      /* дубль */
    WVqPk *q = calloc(1, sizeof *q);
    if (!q || !(q->p = malloc((size_t)n))) { free(q); return; }
    memcpy(q->p, p, (size_t)n);
    q->n = (u16)n; q->seq = seq; q->ts = ts; q->mark = marker; q->at = now_ms();
    v->ring[i] = q;
    if (d > 0 && q->at - v->nack_last >= 100) { v->nack_last = q->at; wv_nack(w, v->head, d); }   /* дыра у головы - NACK сразу */
    wv_drain(w, q->at);
}
/* диагностика: провалы GCM-дешифровки на приёме (первые 10 подробно, дальше каждый 1000-й) */
static i64 g_gcmfail;
static void wv_gcm_fail(const char *tag, const unsigned char *b, int len, int aad, int ext_words) {
    i64 n = ++g_gcmfail;
    if (n <= 10 || n % 1000 == 0)
        win_log("gcm fail %s ssrc=%u seq=%u len=%d aad=%d ext=%d n=%lld", tag,
                (unsigned)((u32)b[8] << 24 | (u32)b[9] << 16 | (u32)b[10] << 8 | b[11]),
                (unsigned)(u16)(b[2] << 8 | b[3]), len, aad, ext_words, (long long)n);
}
/* RTX (RFC 4588): PT кодека + 1, ssrc автора rtx; расшифровка та же, в нагрузке первым - OS,
 * исходный номер пакета; дальше - исходная нагрузка. Поехал в кольцо, как обычный пакет. */
static void wv_rtx(VW *w, const unsigned char *b, int len) {
    if (len < 12 + 20 + 2 || !w->session_ready) return;
    int aad = 12 + (b[0] & 0x0F) * 4, ext_words = 0;
    if (b[0] & 0x10) {
        if (aad + 4 > len) return;
        ext_words = b[aad + 2] << 8 | b[aad + 3];
        aad += 4;
    }
    int clen = len - aad - 20;
    if (clen <= 0 || clen > 1500) return;
    unsigned char iv[12] = {0}, tag[16], plain[1500];
    memcpy(iv, b + len - 4, 4);
    memcpy(tag, b + len - 20, 16);
    if (!gcm(w->dec, false, w->key, iv, b, aad, b + aad, clen, plain, tag)) { wv_gcm_fail("rtx", b, len, aad, ext_words); return; }
    if (w->tw && ext_words) wv_twcc_rx(w, plain, ext_words * 4, (u32)b[8] << 24 | (u32)b[9] << 16 | (u32)b[10] << 8 | b[11], len);
    int end = clen;
    if (b[0] & 0x20) { if (!end || !plain[end - 1] || plain[end - 1] > end) return; end -= plain[end - 1]; }
    if (ext_words * 4 > end) return;
    const unsigned char *p = plain + ext_words * 4;
    int pn = end - ext_words * 4;
    if (pn < 2) return;
    wv_ingest(w, (u16)(p[0] << 8 | p[1]), (u32)b[4] << 24 | (u32)b[5] << 16 | (u32)b[6] << 8 | b[7],
              (b[1] & 0x80) != 0, p + 2, pn - 2);
}
static void wv_pass(VW *w, bool on) { if (w->wv && w->wv->dd) daveDecryptorTransitionToPassthroughMode(w->wv->dd, on); }

/* ---- поток декодера ---- */
static void wq_drop_all(struct WVid *v) {        /* под v->mu */
    for (int i = 0; i < v->qn; i++) { wipe(v->q[i].p, v->q[i].n); free(v->q[i].p); }
    v->qn = 0;
    atomic_store(&v->qbytes, 0);
}
/* ---------- H.264 зрителя: разбор SPS/PPS/заголовков срезов и «1 опорный кадр» ----------
 * Живой замер: FFmpeg держит 6 кадров 720p (8,6 МБ), потому что SPS автора объявляет max_num_ref_frames > 1, хотя
 * WebRTC обычно ссылается только на предыдущий кадр. Наблюдаем поток (поток декодера, до libavcodec): P/I-срезы,
 * num_ref_idx_l0_active = 1, без ref_pic_list_modification, без MMCO (adaptive_ref_pic_marking), без взвешенного
 * предсказания и B-срезов. 60 таких кадров подряд — «взвод»: просим ключевой кадр (PLI) и в его SPS ставим
 * max_num_ref_frames = 1 (список 0 при одном активном опорном и без перестановок — всегда последний опорный кадр,
 * поэтому картинка та же). Любое нарушение условий, ошибка декодера или повреждённый кадр — навсегда для этого
 * потока исходные SPS, новый декодер, PLI.  */
typedef struct {
    bool ok, scal;                               /* разобран; есть матрицы квантования (переписать не берёмся) */
    int id, prof, cons, level, chroma, sep, log2_mfn, poc_type, log2_poc, dpoaz, refs, fmo, vui, br, reorder, maxdec;
    size_t refs_bit, refs_len;                   /* где в RBSP поле max_num_ref_frames (для переписи) */
} H4Sps;
typedef struct { bool ok; int id, sps, cabac, bfpo, nsg, l0def, l1def, wp, wbi, redund; } H4Pps;
enum { H4_OBSERVE, H4_ARMED, H4_ON, H4_OFF };
typedef struct {
    H4Sps sps[4];
    H4Pps pps[8];
    int mode, good;
    bool broken;                                 /* ARMED→ON дал сбой декодера: не перевооружаемся (иначе цикл перепись→сбой→OFF→60 кадров→ARMED навсегда) */
    u8 *buf; size_t cap;                         /* кадр с переписанным SPS */
} H4St;
static int vbr_se(VBr *r) { unsigned k = vbr_ue(r); return k & 1 ? (int)((k + 1) / 2) : -(int)(k / 2); }
static size_t h4_rbsp(const u8 *nal, size_t n, u8 *out, size_t cap) {   /* без заголовка NAL, без 0x03 */
    size_t k = 0;
    int z = 0;
    for (size_t i = 1; i < n && k < cap; i++) {
        u8 b = nal[i];
        if (z >= 2 && b == 3) { z = 0; continue; }
        out[k++] = b;
        z = b == 0 ? z + 1 : 0;
    }
    return k;
}
static void h4_hrd(VBr *r) {
    unsigned c = vbr_ue(r);
    vbr_bits(r, 8);
    for (unsigned i = 0; i <= c && i < 32 && !r->bad; i++) { vbr_ue(r); vbr_ue(r); vbr_bit(r); }
    vbr_bits(r, 20);
}
static bool h4_parse_sps(const u8 *nal, size_t n, H4Sps *s) {
    u8 rb[256];
    size_t rn = h4_rbsp(nal, n < 256 ? n : 256, rb, sizeof rb);
    VBr r = { rb, rn, 0, false };
    memset(s, 0, sizeof *s);
    s->prof = (int)vbr_bits(&r, 8); s->cons = (int)vbr_bits(&r, 8); s->level = (int)vbr_bits(&r, 8);
    s->id = (int)vbr_ue(&r);
    s->chroma = 1;
    int p = s->prof;
    if (p == 100 || p == 110 || p == 122 || p == 244 || p == 44 || p == 83 || p == 86 || p == 118 || p == 128 || p == 138 || p == 139 || p == 134 || p == 135) {
        s->chroma = (int)vbr_ue(&r);
        if (s->chroma == 3) s->sep = (int)vbr_bit(&r);
        vbr_ue(&r); vbr_ue(&r); vbr_bit(&r);
        if (vbr_bit(&r)) s->scal = true;         /* матрицы: дальше не разбираем */
    }
    if (s->scal || r.bad || s->id > 3) return false;
    s->log2_mfn = (int)vbr_ue(&r) + 4;
    s->poc_type = (int)vbr_ue(&r);
    if (s->poc_type == 0) s->log2_poc = (int)vbr_ue(&r) + 4;
    else if (s->poc_type == 1) {
        s->dpoaz = (int)vbr_bit(&r); vbr_se(&r); vbr_se(&r);
        unsigned c = vbr_ue(&r);
        for (unsigned i = 0; i < c && i < 256 && !r.bad; i++) vbr_se(&r);
    }
    s->refs_bit = r.pos;
    s->refs = (int)vbr_ue(&r);
    s->refs_len = r.pos - s->refs_bit;
    vbr_bit(&r); vbr_ue(&r); vbr_ue(&r);
    s->fmo = (int)vbr_bit(&r);
    if (!s->fmo) vbr_bit(&r);
    vbr_bit(&r);
    if (vbr_bit(&r)) { vbr_ue(&r); vbr_ue(&r); vbr_ue(&r); vbr_ue(&r); }
    s->reorder = s->maxdec = -1;
    s->vui = (int)vbr_bit(&r);
    if (s->vui) {
        if (vbr_bit(&r)) { if (vbr_bits(&r, 8) == 255) vbr_bits(&r, 32); }
        if (vbr_bit(&r)) vbr_bit(&r);
        if (vbr_bit(&r)) { vbr_bits(&r, 4); if (vbr_bit(&r)) vbr_bits(&r, 24); }
        if (vbr_bit(&r)) { vbr_ue(&r); vbr_ue(&r); }
        if (vbr_bit(&r)) { vbr_bits(&r, 32); vbr_bits(&r, 32); vbr_bit(&r); }
        int nh = (int)vbr_bit(&r); if (nh) h4_hrd(&r);
        int vh = (int)vbr_bit(&r); if (vh) h4_hrd(&r);
        if (nh || vh) vbr_bit(&r);
        vbr_bit(&r);
        s->br = (int)vbr_bit(&r);
        if (s->br) { vbr_bit(&r); vbr_ue(&r); vbr_ue(&r); vbr_ue(&r); vbr_ue(&r); s->reorder = (int)vbr_ue(&r); s->maxdec = (int)vbr_ue(&r); }
    }
    s->ok = !r.bad;
    return s->ok;
}
static bool h4_parse_pps(const u8 *nal, size_t n, H4Pps *p) {
    u8 rb[64];
    size_t rn = h4_rbsp(nal, n < 64 ? n : 64, rb, sizeof rb);
    VBr r = { rb, rn, 0, false };
    memset(p, 0, sizeof *p);
    p->id = (int)vbr_ue(&r); p->sps = (int)vbr_ue(&r);
    p->cabac = (int)vbr_bit(&r); p->bfpo = (int)vbr_bit(&r);
    p->nsg = (int)vbr_ue(&r);
    if (p->nsg) return false;                    /* FMO — не разбираем дальше */
    p->l0def = (int)vbr_ue(&r); p->l1def = (int)vbr_ue(&r);
    p->wp = (int)vbr_bit(&r); p->wbi = (int)vbr_bits(&r, 2);
    vbr_se(&r); vbr_se(&r); vbr_se(&r);          /* pic_init_qp/qs, chroma_qp_index_offset */
    vbr_bit(&r); vbr_bit(&r);
    p->redund = (int)vbr_bit(&r);
    p->ok = !r.bad && p->id < 8 && p->sps < 4;
    return p->ok;
}
/* заголовок среза: true — подходит под «1 опорный кадр» */
static bool h4_slice(H4St *h, const u8 *nal, size_t n) {
    u8 rb[48];
    size_t rn = h4_rbsp(nal, n < 48 ? n : 48, rb, sizeof rb);
    VBr r = { rb, rn, 0, false };
    int nri = (nal[0] >> 5) & 3, idr = (nal[0] & 31) == 5;
    vbr_ue(&r);
    int st = (int)(vbr_ue(&r) % 5);
    unsigned ppsid = vbr_ue(&r);
    if (ppsid >= 8 || !h->pps[ppsid].ok || !h->sps[h->pps[ppsid].sps].ok) return false;
    const H4Pps *p = &h->pps[ppsid];
    const H4Sps *s = &h->sps[p->sps];
    if (s->sep) vbr_bits(&r, 2);
    vbr_bits(&r, s->log2_mfn);
    if (!s->fmo && vbr_bit(&r)) vbr_bit(&r);     /* field_pic_flag / bottom */
    if (idr) vbr_ue(&r);
    if (s->poc_type == 0) { vbr_bits(&r, s->log2_poc); if (p->bfpo) vbr_se(&r); }
    else if (s->poc_type == 1 && !s->dpoaz) { vbr_se(&r); if (p->bfpo) vbr_se(&r); }
    if (p->redund) vbr_ue(&r);
    if (st == 1) vbr_bit(&r);
    int ovr = 0, l0 = st == 2 ? 0 : p->l0def + 1, mod = 0, mmco = 0;
    if (st == 0 || st == 1 || st == 3) {
        ovr = (int)vbr_bit(&r);
        if (ovr) { l0 = (int)vbr_ue(&r) + 1; if (st == 1) vbr_ue(&r); }
    }
    if (st != 2 && st != 4) {                    /* ref_pic_list_modification l0 (и l1 у B) */
        for (int l = 0; l < (st == 1 ? 2 : 1); l++)
            if (vbr_bit(&r)) { mod = 1; for (int g = 0; g < 32 && !r.bad; g++) { unsigned idc = vbr_ue(&r); if (idc == 3) break; vbr_ue(&r); } }
    }
    bool wp = (p->wp && (st == 0 || st == 3)) || (p->wbi == 1 && st == 1);
    if (!wp && nri) {                            /* dec_ref_pic_marking */
        if (idr) { vbr_bit(&r); mmco = (int)vbr_bit(&r); }   /* long_term_reference_flag */
        else mmco = (int)vbr_bit(&r);            /* adaptive_ref_pic_marking_mode_flag */
    }
    
    return !r.bad && (st == 2 || st == 4 || (st == 0 && l0 == 1)) && !mod && !wp && !mmco;
}
/* SPS с max_num_ref_frames = 1 (остальное — бит в бит). 0 — не переписать. */
static size_t h4_sps_refs1(const u8 *nal, size_t n, const H4Sps *s, u8 *out, size_t cap) {
    u8 rb[256], wb[260];
    size_t rn = h4_rbsp(nal, n < 256 ? n : 256, rb, sizeof rb);
    if (!rn) return 0;
    size_t last = rn * 8;                        /* стоп-бит RBSP — последняя единица */
    while (last > 0 && !((rb[(last - 1) >> 3] >> (7 - ((last - 1) & 7))) & 1)) last--;
    if (!last || s->refs_bit + s->refs_len >= last) return 0;
    last--;
    VBr r = { rb, rn, 0, false };
    VBw w = { wb, sizeof wb, 0, false };
    while (r.pos < s->refs_bit) vbw_bit(&w, vbr_bit(&r));
    vbr_bits(&r, (int)s->refs_len);
    vbw_ue(&w, 1);
    while (r.pos < last) vbw_bit(&w, vbr_bit(&r));
    vbw_bit(&w, 1);
    while (w.pos & 7) vbw_bit(&w, 0);
    if (r.bad || w.bad) return 0;
    size_t wn = w.pos / 8, k = 0;
    if (cap < 1 + wn * 3 / 2 + 2) return 0;
    out[k++] = nal[0];
    int z = 0;
    for (size_t i = 0; i < wn; i++) {
        if (z >= 2 && wb[i] <= 3) { out[k++] = 3; z = 0; }
        out[k++] = wb[i];
        z = wb[i] == 0 ? z + 1 : 0;
    }
    return k;
}
/* кадр Annex B (старт-коды 00 00 00 01 от сборщика): разбор, журнал, при H4_ON/H4_ARMED — SPS с 1 опорным.
 * *ok — все срезы подходят; возврат — кадр для декодера (f или h->buf). */
static const u8 *h4_frame(H4St *h, const u8 *f, size_t n, size_t *on, bool *ok, bool *rewrote) {
    *ok = true; *rewrote = false; *on = n;
    bool rw = h->mode == H4_ARMED || h->mode == H4_ON;
    size_t need = n + 64 + 64;
    if (rw && need > h->cap) { free(h->buf); h->buf = malloc(need); h->cap = h->buf ? need : 0; }
    size_t k = 0;
    bool any_sps = false;
    for (size_t i = 0; i + 4 <= n; ) {
        if (f[i] || f[i + 1] || f[i + 2] || f[i + 3] != 1) { i++; continue; }
        size_t s = i + 4, e = s;
        while (e + 4 <= n && !(f[e] == 0 && f[e + 1] == 0 && f[e + 2] == 0 && f[e + 3] == 1)) e++;
        if (e + 4 > n) e = n;
        const u8 *nal = f + s;
        size_t nn = e - s;
        int t = nn ? nal[0] & 31 : 0;
        const u8 *put = nal;
        size_t putn = nn;
        u8 tmp[512];
        if (t == 7 && nn > 4) {
            H4Sps sp;
            bool pk = h4_parse_sps(nal, nn, &sp);
            if (pk) h->sps[sp.id] = sp;
            any_sps = true;
            if (rw && pk && sp.refs > 1 && (!sp.br || sp.maxdec >= 1)) {
                size_t m = h4_sps_refs1(nal, nn, &sp, tmp, sizeof tmp);
                if (m) { put = tmp; putn = m; *rewrote = true; }
            }
        } else if (t == 8 && nn > 1) {
            H4Pps pp;
            bool pk = h4_parse_pps(nal, nn, &pp);
            if (pk) h->pps[pp.id] = pp;
        } else if ((t == 1 || t == 5) && nn > 1) {
            if (!h4_slice(h, nal, nn)) *ok = false;
        }
        if (rw && h->buf && k + 4 + putn <= h->cap) { memcpy(h->buf + k, "\0\0\0\1", 4); memcpy(h->buf + k + 4, put, putn); k += 4 + putn; }
        i = e;
    }
    (void)any_sps;
    if (!rw || !h->buf || !*rewrote) return f;   /* без переписанного SPS кадр как есть */
    memset(h->buf + k, 0, 64);                  /* запас libavcodec */
    *on = k;
    return h->buf;
}
/* ---------- показ кадра отдельным потоком ----------
 * Декод 1440p (GPU ~9 мс) и масштаб в окно (stb ~13 мс) шли последовательно в одном потоке:
 * 22 мс на кадр при потоке 60 к/с, очередь декодера росла и каждые ~8 с переполнялась
 * (wv qfull: очередь сбрасывалась и показ ждал ключевой — рывки и «отставание»). Теперь декодер
 * копирует готовый I420 в свободный слот и сразу берёт следующий кадр, а масштаб/показ идёт
 * параллельно. Новый кадр вытесняет ещё не начатый показ, поэтому на экране всегда свежий.
 * Слотов два (показ и заполнение), ~7,4 МБ каждый на 3440x1440: освобождаются при остановке. */
typedef struct { u8 *p[3]; int ys, uvs, w, h, bits; size_t need; } WvShowSlot;
typedef struct {
    PlatThread *thr;
    PlatMutex *mu;
    PlatWake *wk;
    WvShowSlot s[2];
    int pend, inuse;                             /* pend — заполнен и ждёт показа, inuse — читает поток показа */
    bool stop;
    i64 acc, mx; int n;                          /* замер масштаба/показа, мс */
} WvShow;
static int wv_show_thread(void *arg) {
    WvShow *s = arg;
    thread_prio(0);
    for (;;) {
        mutex_lock(s->mu);
        if (s->stop) { mutex_unlock(s->mu); break; }
        if (s->pend < 0) {
            mutex_unlock(s->mu);
            Waitable wt = wake_waitable(s->wk);
            plat_wait(&wt, 1, 1000);
            wake_clear(s->wk);
            continue;
        }
        int i = s->pend;
        s->pend = -1;
        s->inuse = i;
        WvShowSlot *t = &s->s[i];
        VidPic p = { 0 };
        p.p[0] = t->p[0]; p.p[1] = t->p[1]; p.p[2] = t->p[2];
        p.s[0] = t->ys; p.s[1] = t->uvs; p.s[2] = t->uvs;
        p.w = t->w; p.h = t->h; p.bits = t->bits;
        mutex_unlock(s->mu);
        i64 t0 = now_ms();
        bool put = gvid_put_pic(&p);
        i64 dt = now_ms() - t0;
        if (put) vw_stat(NULL, 2);
        s->acc += dt;
        if (dt > s->mx) s->mx = dt;
        if (++s->n >= 120) {
            win_log("wv show: масштаб avg=%.1f max=%d | %dx%d %db", (double)s->acc / s->n, (int)s->mx, p.w, p.h, p.bits);
            s->acc = s->mx = 0;
            s->n = 0;
        }
        mutex_lock(s->mu);
        s->inuse = -1;
        mutex_unlock(s->mu);
    }
    return 0;
}
static bool wv_show_start(WvShow *s) {
    memset(s, 0, sizeof *s);
    s->pend = s->inuse = -1;
    s->mu = mutex_new();
    s->wk = wake_new();
    if (!s->mu || !s->wk || !(s->thr = thread_start(wv_show_thread, s))) {
        if (s->mu) mutex_free(s->mu);
        if (s->wk) wake_free(s->wk);
        s->mu = NULL; s->wk = NULL; s->thr = NULL;
        return false;
    }
    return true;
}
static void wv_show_stop(WvShow *s) {
    if (!s->mu) return;
    mutex_lock(s->mu);
    s->stop = true;
    mutex_unlock(s->mu);
    wake_signal(s->wk);
    thread_join(s->thr);
    for (int i = 0; i < 2; i++) {
        if (s->s[i].p[0]) { wipe(s->s[i].p[0], s->s[i].need); free(s->s[i].p[0]); }
        s->s[i].p[0] = s->s[i].p[1] = s->s[i].p[2] = NULL;
        s->s[i].need = 0;
    }
    mutex_free(s->mu); wake_free(s->wk);
    s->mu = NULL; s->wk = NULL; s->thr = NULL;
}
/* Скопировать кадр в слот под показ. Когда слотов нет (окно скрыто) — не копируем вовсе. */
static bool wv_show_put(WvShow *s, const u8 *y, const u8 *u, const u8 *v, int ys, int uvs, int w, int h, int bits) {
    if (!s->mu || w < 2 || h < 2 || (bits != 8 && bits != 10) || !gvid_wanted()) return false;
    int bps = bits == 8 ? 1 : 2, cw = (w + 1) / 2, ch = (h + 1) / 2;
    size_t yn = (size_t)w * h * (size_t)bps, cn = (size_t)cw * ch * (size_t)bps, need = yn + 2 * cn;
    mutex_lock(s->mu);
    int i = s->pend >= 0 ? s->pend : (s->inuse == 0 ? 1 : 0);   /* не трогаем слот, который показывают */
    WvShowSlot *t = &s->s[i];
    if (t->need < need) {
        if (t->p[0]) { wipe(t->p[0], t->need); free(t->p[0]); }
        t->p[0] = malloc(need);
        t->need = t->p[0] ? need : 0;
        t->p[1] = t->p[2] = NULL;
        if (!t->p[0]) { mutex_unlock(s->mu); return false; }
        win_log("wv show: слот %dx%d %db, %zu КБ + %zu КБ", w, h, bits, s->s[0].need / 1024, s->s[1].need / 1024);
    }
    t->p[1] = t->p[0] + yn;
    t->p[2] = t->p[0] + yn + cn;
    if (bits == 8) {
        for (int r = 0; r < h; r++) memcpy(t->p[0] + (size_t)r * w, y + (size_t)r * ys, (size_t)w);
        for (int r = 0; r < ch; r++) {
            memcpy(t->p[1] + (size_t)r * cw, u + (size_t)r * uvs, (size_t)cw);
            memcpy(t->p[2] + (size_t)r * cw, v + (size_t)r * uvs, (size_t)cw);
        }
    } else {
        size_t rw = (size_t)w * 2, rcw = (size_t)cw * 2;
        for (int r = 0; r < h; r++) memcpy(t->p[0] + (size_t)r * rw, y + (size_t)r * ys, rw);
        for (int r = 0; r < ch; r++) {
            memcpy(t->p[1] + (size_t)r * rcw, u + (size_t)r * uvs, rcw);
            memcpy(t->p[2] + (size_t)r * rcw, v + (size_t)r * uvs, rcw);
        }
    }
    t->ys = w * bps; t->uvs = cw * bps; t->w = w; t->h = h; t->bits = bits;
    s->pend = i;
    mutex_unlock(s->mu);
    wake_signal(s->wk);
    return true;
}
static int wv_dec_thread(void *arg) {
    struct WVid *v = arg;
    VidDec *d = NULL;
    int dc = -1;
    i64 last_put = 0;                          /* когда последний раз отдали кадр на показ */
    /* замер декода (GPU+перенос); масштаб меряется в потоке показа */
    i64 acc_dec = 0;
    int n_dec = 0, max_dec = 0;
    WvShow show;
    if (!wv_show_start(&show)) win_log("wv show: поток показа не создан");
    thread_prio(0);                            /* нормальный приоритет: GPU-путь лёгкий, а ниже нормы
                                                * давал отставание очереди на загруженной машине */
    H4St *h4 = calloc(1, sizeof *h4);           /* H.264: разбор параметров и «1 опорный кадр» */
    while (!atomic_load(&v->stop)) {
        Waitable wt = wake_waitable(v->wk);
        plat_wait(&wt, 1, 1000);
        wake_clear(v->wk);
        for (;;) {
            mutex_lock(v->mu);
            if (atomic_load(&v->stop) || !v->qn) { mutex_unlock(v->mu); break; }
            u8 *f = v->q[0].p;
            size_t n = v->q[0].n;
            bool key = v->q[0].key;
            int codec = v->q[0].codec;
            memmove(v->q, v->q + 1, (size_t)(v->qn - 1) * sizeof v->q[0]);
            v->qn--;
            int behind = v->qn;
            atomic_fetch_sub(&v->qbytes, n);
            mutex_unlock(v->mu);
            if (codec != dc || !d) {
                if (codec != dc && h4) { free(h4->buf); memset(h4, 0, sizeof *h4); }   /* новый кодек — наблюдение заново */
                vidgpu_reset();                          /* старый декодер отпускает устройство GPU-показа */
                vdec_free(d); d = vdec_new(codec); dc = codec;
                if (d) vdec_gpu(d, true);                /* крупный вид трансляции: кадр показываем с GPU */
                if (!d) {
                    static long long vn;
                    if (++vn <= 8 || vn % 64 == 0) win_log("wv vdec_new fail codec=%d cnt=%lld", codec, vn);
                }
            }
            const u8 *df = f;
            size_t dn = n;
            if (codec == VC_H264 && h4) {
                bool sok = true, rw = false;
                df = h4_frame(h4, f, n, &dn, &sok, &rw);
                int mref = 0;
                for (int i = 0; i < 4; i++) if (h4->sps[i].ok && h4->sps[i].refs > mref) mref = h4->sps[i].refs;
                if (!sok && h4->mode != H4_OFF) {   /* поток ссылается шире одного кадра — навсегда как есть */
                    bool was_on = h4->mode == H4_ON;
                    win_log("wv h4 off nsok mode=%d", h4->mode);
                    h4->mode = H4_OFF;
                    if (was_on) { vidgpu_reset(); vdec_free(d); d = vdec_new(codec); if (d) vdec_gpu(d, true); atomic_fetch_or(&v->fb, 1); wipe(f, n); free(f); continue; }
                    df = f; dn = n;
                } else if (h4->mode == H4_OBSERVE && sok) {
                    if (++h4->good >= 60 && mref > 1 && !h4->broken) { h4->mode = H4_ARMED; atomic_fetch_or(&v->fb, 1); win_log("wv h4 arm"); }
                } else if (h4->mode == H4_ARMED && rw) { h4->mode = H4_ON; win_log("wv h4 on"); }
            }
            VidPic pic = { 0 };
            i64 td0 = now_ms();
            int r = d ? vdec_frame(d, df, dn, behind > 8 && !key, &pic) : VD_ERR;   /* ускоренный режим только при сильном отставании: иначе без деблокинга качество падает */
            int dt = (int)(now_ms() - td0);
            if (codec == VC_H264 && h4 && h4->mode == H4_ON && (r == VD_ERR || (r == VD_PIC && pic.corrupt))) {
                win_log("wv h4 off dec r=%d corrupt=%d", r, r == VD_PIC && pic.corrupt);
                h4->broken = true;               /* переписанный SPS не декодируется — навсегда исходные SPS */
                h4->mode = H4_OFF;
                vidgpu_reset();
                vdec_done(d); vdec_free(d); d = vdec_new(codec);
                if (d) vdec_gpu(d, true);
                atomic_fetch_or(&v->fb, 1);
                wipe(f, n); free(f);
                continue;
            }
            wipe(f, n);
            free(f);
            if (r == VD_UNSUPPORTED) {
                static long long un;                     /* диагностика: формат, который декодер не берёт */
                if (++un <= 8 || un % 256 == 0) win_log("wv unsup codec=%d cnt=%lld", codec, un);
                atomic_fetch_or(&v->fb, 2); vidgpu_reset(); vdec_free(d); d = NULL; continue;
            }
            if (r == VD_ERR) {
                static long long de;                     /* диагностика: сбои декодера (кандидат в зависания) */
                if (++de <= 8 || de % 256 == 0) win_log("wv decerr n=%d key=%d h4=%d behind=%d cnt=%lld", (int)n, key, h4 ? h4->mode : -1, behind, de);
                vw_stat(NULL, 4); atomic_fetch_add(&v->derr, 1); atomic_fetch_or(&v->fb, 1); continue;
            }
            if (r != VD_PIC) continue;
            if (pic.corrupt) {                   /* битый кадр (потеря пакетов) не показываем: артефакты до ключевого */
                vdec_done(d);
                atomic_fetch_or(&v->fb, 1);
                continue;
            }
            vw_size(pic.w, pic.h);
            /* Показываем самый свежий кадр. Очередь не пуста (декодер отстаёт) — всё равно
             * показываем, но не чаще экранного темпа: иначе при медленном декодировании
             * (большое разрешение, софт) не показывалось НИЧЕГО и трансляция «зависала». */
            i64 now = now_ms();
            /* Показ адаптивный: не чаще 60 к/с, а при отставании очереди (>8 кадров) кадры только
             * декодируем — быстро догоняем поток. Раньше при q=0 показывали каждый кадр (60 к/с),
             * масштаб не успевал, очередь переполнялась и уходила в шторм PLI/IDR (резкое падение
             * качества). Порог 8 оставляет запас до VQ=24. */
            bool due = now - last_put >= 16 && behind <= 8;
            bool put = false;
            if (due && !cam_full_user()) {
                if (pic.gpu) {
                    /* Кадр не сходит с GPU: видеопроцессор масштабирует его в backbuffer swapchain'а,
                     * Present отдаёт DWM. Слоты показа и stb-масштаб не нужны. */
                    put = vidgpu_frame(pic.hwframe, pic.device, pic.context, pic.w, pic.h, pic.bits);
                    if (!put) {                      /* GPU-показ сломался: дальше старый путь, нужен ключевой */
                        static long long gfail;
                        if (++gfail <= 4) win_log("wv gpu off: кадр не показан, дальше CPU-путь cnt=%lld", gfail);
                        vdec_gpu(d, false);
                        atomic_fetch_or(&v->fb, 1);
                    }
                } else {
                    /* Кадр копируется в слот показа и сразу отпускается: масштаб 3440x1440 (13 мс) больше
                     * не задерживает декод, поэтому очередь не растёт и нет сбросов wv qfull. */
                    put = wv_show_put(&show, pic.p[0], pic.p[1], pic.p[2], pic.s[0], pic.s[1], pic.w, pic.h, pic.bits);
                }
                if (put) last_put = now;
            }
            acc_dec += dt; if (dt > max_dec) max_dec = dt;
            if (++n_dec >= 120) {
                win_log("wv perf: dec avg=%.1f max=%d | %dx%d %db q=%d",
                        (double)acc_dec / n_dec, max_dec, pic.w, pic.h, pic.bits, behind);
                acc_dec = 0; n_dec = 0; max_dec = 0;
            }
            vdec_done(d);                        /* своя ссылка на кадр больше не нужна */
            if (put) vw_stat(NULL, 2);
        }
    }
    vidgpu_reset();
    vdec_free(d);
    if (h4) { free(h4->buf); free(h4); }
    wv_show_stop(&show);
    return 0;
}
static void wv_dec_stop(struct WVid *v) {
    if (!v->thr) return;
    atomic_store(&v->stop, true);
    wake_signal(v->wk);
    thread_join(v->thr);
    v->thr = NULL;
    mutex_lock(v->mu);
    wq_drop_all(v);
    mutex_unlock(v->mu);
    mutex_free(v->mu); v->mu = NULL;
    wake_free(v->wk); v->wk = NULL;
}
/* кадр -> очередь декодера: 1 — встал, 0 — нет памяти/потока, 2 — очередь была полна (старый кадр вытеснен).
 * Переполнение НЕ замораживает показ до ключевого кадра автора (у части авторов GOP ~100 с — «стрим завис»):
 * декодер отстаёт (1440p60 софтом, вспышка на ключевом) — старый кадр мимо, новый встаёт, задержка
 * ограничена VQ/60 с. Ключевой пришёл на полной очереди — старое мимо целиком (после него ссылки заново). */
static int wv_enqueue(struct WVid *v, const u8 *f, size_t n, bool key, int codec) {
    if (!v->thr) {
        v->mu = mutex_new();
        v->wk = wake_new();
        atomic_store(&v->stop, false);
        if (!v->mu || !v->wk || !(v->thr = thread_start(wv_dec_thread, v))) {
            if (v->mu) mutex_free(v->mu);
            if (v->wk) wake_free(v->wk);
            v->mu = NULL; v->wk = NULL;
            return 0;
        }
    }
    u8 *c = malloc(n + 64);                      /* + AV_INPUT_BUFFER_PADDING_SIZE нулей для libavcodec */
    if (!c) return 0;
    memcpy(c, f, n);
    memset(c + n, 0, 64);
    int r = 1;
    mutex_lock(v->mu);
    if (v->qn == VQ) {
        /* Очередь полна: декодер не успевает за потоком. Держать десятки кадров нельзя:
         * растёт задержка (картинка уезжает от звука) и вытеснение кадра рвёт ссылки
         * («толстые квадраты» со старыми кадрами). Сбрасываем очередь и ждём ключевой. */
        wq_drop_all(v);
        wv_need(v, "qfull");
        atomic_fetch_or(&v->fb, 1);               /* поток зрителя пошлёт PLI автору */
        r = 2;
    }
    if (r == 2 && !key) {                        /* кадр без ссылок не декодируем: ждём ключевой */
        mutex_unlock(v->mu);
        wipe(c, n);
        free(c);
        static long long qf;
        if (++qf <= 8 || qf % 64 == 0) win_log("wv qfull reset cnt=%lld", qf);
        vw_stat(NULL, 7);
        wake_signal(v->wk);
        return 2;
    }
    v->q[v->qn].p = c; v->q[v->qn].key = key; v->q[v->qn].codec = codec;
    v->q[v->qn].n = n;
    v->qn++;
    atomic_fetch_add(&v->qbytes, n);
    mutex_unlock(v->mu);
    if (r == 2) vw_stat(NULL, 7);
    wake_signal(v->wk);
    return r;
}
static void wv_drop_decoder(struct WVid *v) {   /* поток декодера, декодер и буферы — до нуля */
    wv_dec_stop(v);
    if (v->pl) { wipe(v->pl, v->plcap); free(v->pl); v->pl = NULL; v->plcap = 0; }
}
static void wv_free(VW *w) {
    struct WVid *v = w->wv;
    if (!v) return;
    wv_drop_decoder(v);
    h264_asm_free(v->as);
    wvq_free_all(v);                             /* кольцо: пакеты в куче - освободить до затирания */
    if (v->dd) daveDecryptorDestroy(v->dd);
    wipe(v, sizeof *v);
    free(v);
    w->wv = NULL;
}
static void wv_feedback(VW *w) {                 /* итоги потока декодера */
    struct WVid *v = w->wv;
    int fb = atomic_exchange(&v->fb, 0);
    if (fb & 2) { v->unsup = true; vw_stat(w, 6); }
    if (fb & 1) {                                /* диагностика: кто возвращает need_idr (декодер сброшен) */
        static long long f1;
        if (++f1 <= 8 || f1 % 256 == 0) win_log("wv need from-dec cnt=%lld", f1);
        wv_need(v, "dec"); wv_pli(w);
    }
}
static void wv_frame(VW *w, const u8 *f, size_t n, bool idr, bool sps) {
    struct WVid *v = w->wv;
    wv_feedback(w);
    if (idr) {                                   /* диагностика: доходит ли ключевой кадр до этого места */
        static long long ii;
        if (++ii <= 8 || ii % 128 == 0) win_log("wv idr n=%d sps=%d need=%d cnt=%lld", (int)n, sps ? 1 : 0, v->need_idr ? 1 : 0, ii);
    }
    if (v->unsup && !sps) return;
    /* самопочинка: need_idr держится непрерывно дольше 3 с при живом потоке — путь застрял (дешифратор,
     * сборщик или декодер вечно сбоят). Разбираем всё до нуля; wv_rtp соберёт путь заново на следующем пакете */
    if (!v->need_idr) v->idr_since = 0;
    else if (!v->idr_since) v->idr_since = now_ms();
    else if (now_ms() - v->idr_since > 3000) {
        static long long hc;                     /* диагностика: сколько раз чинили застрявший путь */
        int derr = atomic_exchange(&v->derr, 0);
        if (++hc <= 8 || hc % 32 == 0) win_log("wv heal cnt=%lld derr=%d", hc, derr);
        /* декодер перезапускаем, только если он реально сбоял: холодный старт (контекст, буферы 1440p) после
         * следующего ключевого кадра успевал переполнить очередь и снова уводить в ожидание — вечный завис */
        if (derr) wv_drop_decoder(v);
        h264_asm_free(v->as);
        v->as = NULL;                            /* wv_rtp: vid_asm_new на следующем пакете того же потока */
        wvq_free_all(v);
        v->idr_since = 0;                        /* новое окно наблюдения для пересобранного пути */
        wv_pli(w);
        return;                                  /* need_idr остаётся: снимет только удачный IDR */
    }
    if (v->need_idr && !idr) { wv_pli(w); return; }
    size_t cap = w->dave && v->dd ? daveDecryptorGetMaxPlaintextByteSize(v->dd, DAVE_MEDIA_TYPE_VIDEO, n) : n;
    if (cap < n) cap = n;
    if (cap > v->plcap) {
        u8 *nb = malloc(cap);
        if (!nb) return;
        if (v->pl) { wipe(v->pl, v->plcap); free(v->pl); }
        v->pl = nb;
        v->plcap = cap;
    }
    const u8 *out = f;
    size_t pn = n;
    if (w->dave) {
        /* сессия E2EE есть: каждый кадр — через дешифратор автора (libdave сам читает открытые диапазоны из
         * хвоста кадра, кодек ему не нужен); открытый кадр примет только сама libdave (переходный режим). */
        if (!v->dd || v->dd_user != w->wuser) wv_ratchet(w);
        size_t wr = 0;
        int drc = v->dd ? (int)daveDecryptorDecrypt(v->dd, DAVE_MEDIA_TYPE_VIDEO, f, n, v->pl, v->plcap, &wr) : -99;
        if (drc != DAVE_DECRYPTOR_RESULT_CODE_SUCCESS) {
            static long long df;                 /* диагностика: вечный сбой дешифратора автора — главный кандидат в зависания */
            if (++df <= 8 || df % 256 == 0) {
                char hex[120]; int hi = 0;       /* первые байты собранного кадра: старт-коды, SPS/PPS, хвост с magic */
                for (int i = 0; i < 48 && i < (int)n && hi < (int)sizeof hex - 3; i++) hi += snprintf(hex + hi, sizeof hex - hi, "%02x", f[i]);
                char tail[48]; int ti = 0;
                size_t t0 = n > 16 ? n - 16 : 0;
                for (size_t i = t0; i < n && ti < (int)sizeof tail - 3; i++) ti += snprintf(tail + ti, sizeof tail - ti, "%02x", f[i]);
                win_log("wv davefail drc=%d n=%d idr=%d cnt=%lld head=%s tail=%s", drc, (int)n, idr, df, hex, tail);
            }
            vw_stat(w, 3);
            wv_need(v, "dave");
            wv_pli(w);
            return;
        }
        out = v->pl;
        pn = wr;
    }
    int en = wv_enqueue(v, out, pn, idr, v->codec);
    if (!en) { wv_need(v, "oom"); wv_pli(w); return; }   /* нет памяти/потока: только так и можно зависнуть */
    if (en == 2) wv_pli(w);                       /* вытеснили кадр — просим ключевой, чтобы починить ссылки */
    if (idr) {
        if (v->need_idr) win_log("wv idr-ok n=%d", (int)pn);   /* диагностика: ключевой снял need_idr */
        v->need_idr = false; v->unsup = false;
        v->need_since = 0;
        v->pli_wait = 0;                         /* ключевой дошёл — шкала повторных PLI с нуля */
    }
}
static void wv_rtp(VW *w, const unsigned char *b, int len) {
    if (len < 12 + 20 || !w->session_ready) return;
    u32 ssrc = (u32)b[8] << 24 | (u32)b[9] << 16 | (u32)b[10] << 8 | b[11];
    int codec = vc_of_pt(b[1] & 0x7F);
    if (codec < 0) return;
    if (!(watch_codec_set(w->wwide) >> codec & 1)) atomic_store(&VWa.outside, true);   /* не объявляли — признак отката */
    int aad = 12 + (b[0] & 0x0F) * 4, ext_words = 0;
    if (b[0] & 0x10) {
        if (aad + 4 > len) return;
        ext_words = b[aad + 2] << 8 | b[aad + 3];
        aad += 4;
    }
    int clen = len - aad - 20;
    if (clen <= 0 || clen > 1500) return;
    unsigned char iv[12] = {0}, tag[16], plain[1500];
    memcpy(iv, b + len - 4, 4);
    memcpy(tag, b + len - 20, 16);
    if (!gcm(w->dec, false, w->key, iv, b, aad, b + aad, clen, plain, tag)) { wv_gcm_fail("rtp", b, len, aad, ext_words); return; }
    if (w->tw && ext_words) wv_twcc_rx(w, plain, ext_words * 4, ssrc, len);   /* TWCC до ssrc-фильтра: RTX и новый поток тоже в счётчике */
    int end = clen;
    if (b[0] & 0x20) { if (!end || !plain[end - 1] || plain[end - 1] > end) return; end -= plain[end - 1]; }
    if (ext_words * 4 > end) return;
    if (!w->wvssrc) w->wvssrc = ssrc;            /* op 12 ещё не пришёл: первый видеопоток сервера трансляции */
    if (ssrc != w->wvssrc) {                     /* новый ssrc автора без op 12: пакеты мимо — показать, не молчать */
        static long long sm;
        if (++sm <= 8 || sm % 1024 == 0) win_log("wv ssrc drop have=%u got=%u cnt=%lld", w->wvssrc, ssrc, (long long)sm);
        return;
    }
    const unsigned char *p = plain + ext_words * 4;
    int pn = end - ext_words * 4;

    if (!w->wv) {
        w->wv = calloc(1, sizeof *w->wv);
        if (!w->wv) return;
        wv_need(w->wv, "new");
        w->wv->codec = -1;
        w->wv->hold = WV_HOLD_MS;
    }
    struct WVid *v = w->wv;
    /* Видео не видно — но останавливаем путь ТОЛЬКО когда окно свёрнуто/в трее (!gb_video_shown): там
     * действительно нечего показывать, память — до нуля, при возврате need_idr + первый PLI сразу.
     * Окно живо, а область не заявлена (меню/чат/cover/крупная камера/phase): НЕ останавливаем — gv_put и так
     * блокируется gvid_wanted, а сборка и декодер продолжают идти; при возврате показ возобновляется сразу,
     * без ожидания ключевого кадра автора (его GOP ~100 с — раньше это был «чёрный экран до перезахода»).
     * Кроме «не поддерживается»: ui тогда растр не заявляет (пишет текст), а ключевые кадры с параметрами
     * всё равно пробуем — вдруг автор сменил формат. */
    if ((!gvid_wanted() || cam_full_user()) && !v->unsup) {
        if (!gb_video_shown()) {                  /* окно скрыто: полная остановка (как раньше) */
            if (v->thr || v->as || v->pl) {
                static long long hd;              /* диагностика: need_idr из-за скрытой области видео */
                if (++hd <= 4 || hd % 512 == 0) win_log("wv hidden want=%d cam=%d cnt=%lld", gvid_wanted() ? 1 : 0, cam_full_user() ? 1 : 0, hd);
                wv_drop_decoder(v); h264_asm_free(v->as); v->as = NULL;
            }
            wvq_free_all(v);                     /* кольцо мимо: пока скрыто, пакеты всё равно не собираем */
            wv_need(v, "hidden");
            v->pli_wait = 0;                     /* возврат к показу — первый PLI сразу */
            return;
        }
        static long long pd;                     /* живое окно, область не заявлена: поток продолжаем */
        if (++pd <= 4 || pd % 1024 == 0) win_log("wv pause want=%d cam=%d cnt=%lld", gvid_wanted() ? 1 : 0, cam_full_user() ? 1 : 0, pd);
    }
    if (!v->as || v->ssrc != ssrc || v->codec != codec) {
        bool fresh = v->ssrc != ssrc || v->codec != codec;   /* реальная смена потока, а не пересборка heal */
        if (v->codec != codec) { h264_asm_free(v->as); v->as = NULL; v->unsup = false; vw_size(0, 0); }   /* автор сменил кодек */
        if (!v->as) v->as = vid_asm_new(codec, 0);
        else h264_asm_reset(v->as);
        win_log("wv reasm ssrc=%u was=%u codec=%d was=%d", ssrc, v->ssrc, codec, v->codec);   /* диагностика: need_idr из-за смены потока */
        v->ssrc = ssrc;
        v->codec = codec;
        wv_need(v, "reasm");
        /* Шкалу повторных PLI обнуляем только при смене ssrc/кодека. Heal (wv_frame, раз в 3 с при застрявшем
         * need_idr) тоже пересобирает путь и сюда попадает — если там обнулять, backoff сбрасывается и PLI идут
         * каждые ~0.5 с: лестница кодера автора давится, качество 720p падает. */
        if (fresh) v->pli_wait = 0;              /* новый поток — шкала повторных PLI с нуля */
        v->hold = WV_HOLD_MS;                    /* новый поток - пауза с базы */
        wvq_free_all(v);                         /* чужой кодек/ssrc - кольцо старого потока только мешает */

        wv_pli(w);                               /* начали смотреть (или снова видно, или новый кодек) — ключевой сразу */
    }
    if (!v->as) return;
    wv_ingest(w, (u16)(b[2] << 8 | b[3]), (u32)b[4] << 24 | (u32)b[5] << 16 | (u32)b[6] << 8 | b[7],
              (b[1] & 0x80) != 0, p, pn);
}

static int watch_thread(void *arg) {
    VW *w = arg;
    t_stream = true;
    t_watch = true;
    thread_audio_priority();
    w->udp = -1;
    socks_reset(&w->sx);
    w->enc = EVP_CIPHER_CTX_new();
    w->dec = EVP_CIPHER_CTX_new();
    w->tw = calloc(1, sizeof *w->tw);            /* TWCC-фидбек против зажима битрейта SFU */
    const char *why = "stop";                    /* причина выхода из цикла — в winlog (разбор пауз трансляции) */
    win_log("watch: thread begin wide=%d", (int)w->wwide);
    char err[128] = "", hm[96], ho[96];
    dev_hints(hm, ho);
    w->au = g_audio_fake ? NULL : audio_open_out(ho[0] ? ho : NULL, err, sizeof err);
    bool proxy_bad = false;
    if (!ws_connect(w, 10, &proxy_bad)) {
        if (!atomic_load(&VWa.stop)) vw_net_error(w, ui_tr("сервер трансляции недоступен"), ui_tr("VLESS: сервер трансляции недоступен через туннель"));
        why = "ws_connect";
        goto out;
    }
    i64 next_mix = now_ms(), next_gc = 0, next_tick = now_ms() + 10000;
    bool live = false;
    i64 fb_t = 0;                                /* откат набора кодеков (golive_fallback) */
    long long fb_wanted = 0, fb_first = -1;
    int fb_res = 0;
    /* зависание ключевого кадра: need_idr держится живой поток без единого IDR — PLI не помогают, помогает только
     * переподключение (в журнале: окна 260 с и 546 с без IDR, разрыв соединения снял зависание за 1.6 с). */
    i64 next_stuck = now_ms() + 1000;
    long long last_vpk = 0;
    while (!atomic_load(&VWa.stop)) {
        Waitable wt[4];
        int n = 0;
        if (w->ws_wait) wt[n++] = sockwait_get(w->ws_wait);
        if (w->sx_wait) wt[n++] = sockwait_get(w->sx_wait);
        if (w->udp_wait && w->session_ready) wt[n++] = sockwait_get(w->udp_wait);
        wt[n++] = wake_waitable(VWa.cmd);
        i64 now = now_ms(), t = next_mix;
        if (w->next_hb && w->next_hb < t) t = w->next_hb;
        plat_wait(wt, n, (int)(t > now ? t - now : 0));
        wake_clear(VWa.cmd);
        if (w->sx_wait) {
            sockwait_clear(w->sx_wait);
            if (!socks_alive(&w->sx)) { vw_net_error(w, "", ui_tr("VLESS: туннель для трансляции оборвался")); why = "socks"; break; }
        }
        if (w->ws_wait) { sockwait_clear(w->ws_wait); vw_read_ws(w); }
        if (atomic_load(&VWa.stop)) { why = "stop"; break; }
        if (w->ws_dead) { status_set(VS_FAILED, ui_tr("соединение трансляции оборвалось")); why = "ws_dead"; break; }
        if (w->udp_wait) {
            sockwait_clear(w->udp_wait);
            unsigned char pk[2048];
            int k;
            for (int g = 0; g < 512 && (k = vudp_recv(w, pk, sizeof pk)) >= 0; g++) {
                if (k < 12 || (pk[0] >> 6) != 2) continue;
                int pt = pk[1] & 0x7F;
                if (pt == 120) { on_rtp(w, pk, k); atomic_fetch_add(&VWa.apk, 1); }
                else if (vc_of_pt(pt) >= 0) { atomic_fetch_add(&VWa.vpk, 1); wv_rtp(w, pk, k); }
                else if (vc_of_pt((pt - 1) & 0x7F) >= 0) wv_rtx(w, pk, k);   /* RTX (PT кодека + 1) — починка дыр */
            }
            struct WVid *v = w->wv;
            atomic_store(&VWa.lbytes, v ? sizeof *v + h264_asm_bytes(v->as) + v->plcap + atomic_load(&v->qbytes) : 0);
        }
        now = now_ms();
        if (now >= next_tick) {                 /* пульс потока зрителя: видно, жив ли цикл во время пауз */
            next_tick = now + 10000;
            GoVideoStats vs;                    /* диагностика: собрано/показано и состояние need_idr/очереди */
            voice_watch_vstats(&vs);
            struct WVid *vv = w->wv;
            win_log("watch tick: ready=%d dave=%d udp=%d dead=%d hb=%d vpk=%lld apk=%lld fr=%lld sh=%lld ls=%lld df=%lld de=%lld need=%d qn=%d qf=%lld",
                    w->session_ready ? 1 : 0, w->dave_on ? 1 : 0, w->udp, w->ws_dead ? 1 : 0,
                    w->hb_acked ? 1 : 0, (long long)atomic_load(&VWa.vpk), (long long)atomic_load(&VWa.apk),
                    (long long)vs.frames, (long long)vs.shown, (long long)vs.lost, (long long)vs.dave_fail,
                    (long long)vs.dec_err, vv && vv->need_idr ? 1 : 0, vv ? vv->qn : -1, (long long)vs.qfull);
        }
        if (!live && w->session_ready && (!w->dave || w->dave_on)) { live = true; status_set(VS_CONNECTED, NULL); fb_t = now; win_log("watch: connected dave=%d", w->dave ? 1 : 0); }   /* ключи DAVE согласованы */
        if (live && fb_res == 0 && now - fb_t >= 500) {   /* откат набора кодеков: считаем только пока видео видно */
            if (gvid_wanted()) fb_wanted += now - fb_t;
            fb_t = now;
            GoVideoStats vs;
            voice_watch_vstats(&vs);
            if (vs.frames > 0 && fb_first < 0) fb_first = fb_wanted;
            WatchFbIn fi = { w->wwide, atomic_load(&VWa.outside) && fb_wanted > 0, atomic_load(&VWa.vpk), vs.frames, vs.shown, fb_wanted, fb_first };
            fb_res = golive_fallback(&fi);
            if (fb_res == 1) {  atomic_store(&VWa.want_wide, true); wake_signal(g_wake); win_log("watch: wide needed, rewatch"); }
            if (fb_res == 2) {                   /* и широкий набор не дал картинки: понятная ошибка, звук идёт */
                
                vw_stat(w, 6);
            }
        }
        /* автор молчит по PLI: need_idr держится дольше 15 с при живом потоке (пакеты идут, видео видно) —
         * единственный лекарство по опыту журнала — переподключение тем же набором (want_rewatch -> golive_wstate).
         * Просим не чаще раза в 45 с; скрытое видео, пауза автора и «не поддерживается» — часы стоят. */
        if (now >= next_stuck) {
            next_stuck = now + 1000;
            struct WVid *sv = w->wv;
            long long svpk = atomic_load(&VWa.vpk);
            bool grew = svpk > last_vpk;
            last_vpk = svpk;
            if (sv && sv->need_idr && live && w->udp >= 0 && fb_res != 2 && !sv->unsup && gvid_wanted() && !cam_full_user()) {
                if (!sv->need_since) sv->need_since = now;
                else if (grew && now - sv->need_since > 15000 && now - atomic_load(&VWa.last_rw) > 45000) {
                    atomic_store(&VWa.last_rw, now);
                    atomic_store(&VWa.want_rewatch, true);
                    wake_signal(g_wake);
                    win_log("watch: idr stuck %lld s, rewatch", (long long)((now - sv->need_since) / 1000));
                }
            } else if (sv) sv->need_since = 0;     /* показ скрыт/поток ушёл — часы в ноль, начнём заново при возврате */
        }
        /* такт микшера: 10 мс, пока есть источники звука; без них — 40 мс (устройство держит ~60 мс тишины), без
         * устройства — раз в секунду. Пришёл первый пакет звука — поток и так проснётся по UDP, такт догонит */
        if (now >= next_mix) { mix_out(w); next_mix = now + (!w->au ? 1000 : w->nsrc ? 10 : 40); }
        if (w->tw && now >= w->tw->next_send) { wv_twcc_send(w); w->tw->next_send = now + WVTW_PERIOD; }
        if (now >= next_gc) {
            next_gc = now + 1000;
            for (int i = w->nsrc - 1; i >= 0; i--)
                if (now - w->src[i].last_pkt > 30000) { src_free(&w->src[i]); w->src[i] = w->src[--w->nsrc]; }
        }
        if (w->next_hb && now >= w->next_hb) {
            if (!w->hb_acked && w->hb_interval) { win_log("watch: hb без ответа, нога закрыта"); status_set(VS_FAILED, ui_tr("сервер трансляции не отвечает")); why = "hb"; break; }
            vw_heartbeat(w);
            w->next_hb = now + (w->hb_interval ? w->hb_interval : 15000);
        }
        if (w->session_ready && w->udp >= 0 && now >= w->next_ka) {
            unsigned char ka[2] = { 0x13, 0x37 };
            vudp_send(w, ka, 2);
            w->next_ka = now + 5000;
        }
    }
out:
    win_log("watch: thread exit why=%s", why);
    for (int i = 0; i < w->nsrc; i++) src_free(&w->src[i]);
    if (w->tw) { wipe(w->tw, sizeof *w->tw); free(w->tw); w->tw = NULL; }
    wv_free(w);
    atomic_store(&VWa.lbytes, 0);
    if (w->dave) daveSessionDestroy(w->dave);
    if (w->enc) EVP_CIPHER_CTX_free(w->enc);
    if (w->dec) EVP_CIPHER_CTX_free(w->dec);
    if (w->ws_wait) sockwait_free(w->ws_wait);
    if (w->udp_wait) sockwait_free(w->udp_wait);
    if (w->sx_wait) sockwait_free(w->sx_wait);
    if (w->ws) curl_easy_cleanup(w->ws);
    udp_close(w->udp);
    socks_close(&w->sx);
    if (w->au) audio_close(w->au);
    buf_free(&w->in);
    if (w->mix_acc) { wipe(w->mix_acc, 4800 * 2 * sizeof(int32_t)); free(w->mix_acc); }
    if (w->mix_out) { wipe(w->mix_out, 4800 * 2 * sizeof(int16_t)); free(w->mix_out); }
    if (w->pcm) { wipe(w->pcm, 5760 * 2 * sizeof(int16_t)); free(w->pcm); }
    if (w->ws_buf) { wipe(w->ws_buf, VW_WSBUF); free(w->ws_buf); }
    wipe(w->key, sizeof w->key);
    wipe(w->token, sizeof w->token);
    json_done();
    return 0;
}

void voice_watch_counts(long long *apkts, long long *vpkts) { *apkts = atomic_load(&VWa.apk); *vpkts = atomic_load(&VWa.vpk); }
void voice_watch_vstats(GoVideoStats *o) {
    memset(o, 0, sizeof *o);
    if (VWa.smu) { mutex_lock(VWa.smu); *o = VWa.vs; mutex_unlock(VWa.smu); }
    o->bytes = atomic_load(&VWa.lbytes) + vdec_bytes() + gvid_bytes() + vidgpu_bytes();
}

void voice_watch_stop(void) {
    if (!VWa.thr) return;
    win_log("watch: stopping");
    atomic_store(&VWa.stop, true);
    wake_signal(VWa.cmd);
    thread_join(VWa.thr);
    VWa.thr = NULL;
    if (VWa.w) { wipe(VWa.w, sizeof *VWa.w); free(VWa.w); VWa.w = NULL; }
    gvid_close();                                /* растр окна — затереть и освободить */
    vidgpu_close();                              /* swapchain/визуал GPU-показа — освободить */
    mem_trim_force();                            /* декодер/DAVE/растр окна освобождены — вернуть куче системе */
    win_log("watch: stopped");
}

/* STREAM_SERVER_UPDATE для трансляции, которую смотрим (главный поток) */
bool voice_watch_take_wide(void) { return atomic_exchange(&VWa.want_wide, false); }
/* поток зрителя: автор не отдаёт ключевые кадры — переподключиться тем же набором (один раз) */
bool voice_watch_take_rewatch(void) { return atomic_exchange(&VWa.want_rewatch, false); }
bool voice_watch_start(const char *endpoint, const char *token, const char *server_id, u64 rtc_channel_id, u64 author, bool wide, char *err, size_t errn) {
    if (O.demo) return false;
    win_log("watch: start wide=%d author=%llu", (int)wide, (unsigned long long)author);
    voice_watch_stop();
    if (!VWa.cmd) VWa.cmd = wake_new();
    if (!VWa.smu) VWa.smu = mutex_new();
    mutex_lock(VWa.smu);
    memset(&VWa.vs, 0, sizeof VWa.vs);
    mutex_unlock(VWa.smu);
    gvid_open();
    VW *w = xcalloc(1, sizeof *w);
    w->stream = w->watch = true;
    w->stopf = &VWa.stop;
    w->wauthor = w->wuser = author;              /* ключ DAVE автора можно ставить и до op 12 */
    w->wwide = wide;
    atomic_store(&VWa.want_wide, false);
    atomic_store(&VWa.want_rewatch, false);
    atomic_store(&VWa.outside, false);
    char *e = NULL;
    unsigned long long sid = server_id ? strtoull(server_id, &e, 10) : 0;
    bool safe = sid && e && !*e && token && *token && strlen(token) < sizeof w->token && V.session[0];
    for (const char *c = token; safe && *c; c++) safe = (*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || *c == '.' || *c == '_' || *c == '-';
    if (!safe || !host_ok(endpoint, w->host, sizeof w->host)) {
        free(w);
        snprintf(err, errn, "%s", ui_tr("неверные данные сервера трансляции"));
        return false;
    }
    VlessState vl = vless_state();
    if (vl != VL_OFF) {
        const char *u = vless_proxy_url();
        int sport = 0;
        if (vl != VL_UP || !u || strlen(u) >= sizeof w->proxy ||
            !vless_socks(w->sx_ip, sizeof w->sx_ip, &sport, w->sx_user, sizeof w->sx_user, w->sx_pass, sizeof w->sx_pass)) {
            wipe(w, sizeof *w);
            free(w);
            snprintf(err, errn, "%s", ui_tr("VLESS: туннель не работает - трансляция не подключена"));
            return false;
        }
        snprintf(w->proxy, sizeof w->proxy, "%s", u);
        w->sx_port = sport;
        w->via_socks = true;
    }
    {
        const char *pc = strchr(endpoint, ':');
        int port = pc ? atoi(pc + 1) : 0;
        w->vport = port > 0 && port < 65536 ? port : 0;
    }
    ep_path(endpoint, w->path, sizeof w->path);   /* маршрут из endpoint (новые узлы) */
    win_log("watch: endpoint raw=%s host=%s port=%d path=%s", endpoint, w->host, w->vport, w->path[0] ? w->path : "-");
    win_log("watch: sess=%d sid=%llu cur_g=%llu cur_ch=%llu phase=%d", V.session[0] ? 1 : 0, (unsigned long long)sid,
            (unsigned long long)V.st.guild_id, (unsigned long long)V.st.channel_id, (int)V.st.phase);
    w->server_id = sid;
    w->channel_id = (u64)sid - 1;               /* группа DAVE трансляции, как у автора */
    w->ident_ch = rtc_channel_id ? rtc_channel_id : sid;   /* v9 identify: rtc_channel_id из STREAM_CREATE */
    w->me = S.me_id;
    snprintf(w->session, sizeof w->session, "%s", V.session);
    snprintf(w->token, sizeof w->token, "%s", token);
    win_log("watch: ident sid=%llu ch=%llu dave=%llu", (unsigned long long)w->server_id,
            (unsigned long long)w->ident_ch, (unsigned long long)w->channel_id);
    atomic_store(&VWa.stop, false);
    atomic_store(&VWa.apk, 0);
    atomic_store(&VWa.vpk, 0);
    VWa.w = w;
    vidgpu_begin();                              /* крупный вид: GPU-показ разрешён с первого кадра */
    VWa.thr = thread_start(watch_thread, w);
    if (!VWa.thr) { wipe(w, sizeof *w); free(w); VWa.w = NULL; vidgpu_close(); snprintf(err, errn, "%s", ui_tr("не удалось запустить поток")); return false; }
    return true;
}

int voice_stream_selftest(void (*check)(bool ok, const char *what)) {
    {   /* H.264 зрителя: SPS High с 4 опорными и VUI (bitstream_restriction) -> max_num_ref_frames = 1, прочее то же */
        u8 wb[64], nal[96];
        VBw w = { wb, sizeof wb, 0, false };
        vbw_bits(&w, 100, 8); vbw_bits(&w, 0, 8); vbw_bits(&w, 31, 8); vbw_ue(&w, 0);
        vbw_ue(&w, 1); vbw_ue(&w, 0); vbw_ue(&w, 0); vbw_bit(&w, 0); vbw_bit(&w, 0);   /* chroma 4:2:0, 8 бит, без матриц */
        vbw_ue(&w, 0); vbw_ue(&w, 2); vbw_ue(&w, 4); vbw_bit(&w, 0);                  /* log2_mfn 4, poc 2, refs 4 */
        vbw_ue(&w, 79); vbw_ue(&w, 44); vbw_bit(&w, 1); vbw_bit(&w, 1); vbw_bit(&w, 0); /* 1280x720, frame_mbs_only */
        vbw_bit(&w, 1); vbw_bits(&w, 0, 8);                                            /* VUI: всё нет, кроме br */
        vbw_bit(&w, 1); vbw_bit(&w, 1); vbw_ue(&w, 2); vbw_ue(&w, 1); vbw_ue(&w, 16); vbw_ue(&w, 16); vbw_ue(&w, 0); vbw_ue(&w, 4);
        vbw_bit(&w, 1);
        while (w.pos & 7) vbw_bit(&w, 0);
        size_t k = 0;
        nal[k++] = 0x67;
        for (size_t i = 0; i < w.pos / 8; i++) nal[k++] = wb[i];
        H4Sps a, b;
        u8 out[128];
        bool pa = h4_parse_sps(nal, k, &a);
        size_t m = pa ? h4_sps_refs1(nal, k, &a, out, sizeof out) : 0;
        bool pb = m && h4_parse_sps(out, m, &b);
        check(pa && a.refs == 4 && a.br && a.maxdec == 4 && pb && b.refs == 1 && b.prof == 100 && b.level == 31 && b.log2_mfn == 4
              && b.poc_type == 2 && b.br && b.reorder == 0 && b.maxdec == 4 && b.vui,
              "Go Live зритель: SPS H.264 High, 4 опорных -> max_num_ref_frames 1, остальные поля (VUI, bitstream_restriction) те же");
    }
    static const u8 sps[] = { 0x67, 0x42, 0x00, 0x1f, 0xa6, 0x80, 0x50, 0x05, 0xb9 };
    u8 a[400], b[400];
    size_t na = vs_sps_vui(sps, sizeof sps, a, sizeof a);
    size_t nb = na ? vs_sps_vui(a, na, b, sizeof b) : 1;
    bool same_head = na > sizeof sps - 1 && !memcmp(a, sps, 4);
    char w[200];
    snprintf(w, sizeof w, "Go Live: SPS без VUI -> VUI с bitstream_restriction (%zu -> %zu Б), повторно не меняется", sizeof sps, na);
    check(na && nb == 0 && same_head, w);
    /* звук трансляции (без сети и устройства): без потока очередь не растёт; без DAVE кадр не уходит;
     * Opus 48 кГц стерео AUDIO 128 кбит/с — кадр 20 мс помещается в ячейку очереди */
    {
        int q0 = vs_aqn;
        u8 fake[8] = { 1, 2, 3 };
        voice_stream_audio(fake, sizeof fake, 960);
        VW *vw = calloc(1, sizeof *vw);
        long long s0 = vs_asent;
        bool made = vw != NULL;
        if (vw) { vw->session_ready = true; vw->ssrc = 1; vs_send_audio(vw, fake, 3, 0); free(vw); }
        int e = 0, n = -1;
        OpusEncoder *oe = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &e);
        if (oe) {
            opus_encoder_ctl(oe, OPUS_SET_BITRATE(128000));
            int16_t pcm[960 * 2];
            for (int i = 0; i < 960; i++) pcm[2 * i] = pcm[2 * i + 1] = (int16_t)((i * 37) % 6000 - 3000);
            u8 pk[1500];
            n = opus_encode(oe, pcm, 960, pk, sizeof pk);
            opus_encoder_destroy(oe);
        }
        snprintf(w, sizeof w, "звук трансляции: без потока очередь пуста, без DAVE не шлётся, Opus 20 мс стерео = %d Б (<= %zu)", n, sizeof vs_aq[0].p);
        check(vs_aqn == q0 && vs_asent == s0 && made && n > 0 && n <= (int)sizeof vs_aq[0].p, w);
    }
    {   /* пейсер: полное ведро - сразу; вспышка 100 пакетов по 1100 Б из пустого ~ 167 мс (720 Б/мс) */
        atomic_store(&vs_press_lvl, 0);          /* шаг лестницы детерминированно с нуля */
        vs_pace.t = plat_now_us() / 1000;
        vs_pace.left = vs_pace_rate() * VS_PACE_MS;
        int full_ms = vs_pace_ms(1100);
        vs_pace_take(1100);
        vs_pace.t = plat_now_us() / 1000;
        vs_pace.left = 0;
        int burst_ms = 0;
        for (int i = 0; i < 100; i++) {
            int ms = vs_pace_ms(1100);
            vs_pace.left += (double)ms * vs_pace_rate();   /* как реальный сон: во время ожидания токены текут */
            vs_pace_take(1100);
            burst_ms += ms;
        }
        char pw[160];
        snprintf(pw, sizeof pw, "пейсер: полное ведро %d мс, вспышка 100 пакетов по 1100 Б из пустого - %d мс (пол 167)", full_ms, burst_ms);
        check(full_ms == 0 && burst_ms >= 150 && burst_ms <= 230, pw);
    }
    {   /* лестница: доля NACK > 12% - шаг вниз; единичные потери не растят; < 2% три секунды - шаг назад */
        VsPressState p = {0};
        long long nk = 0, sn = 0;                 /* nk — NACK всего, sn — отправлено всего */
        sn += 1000; nk += 130; bool up1 = vs_press_next(&p, nk, sn) == 1;
        sn += 1000; nk += 150; bool up2 = vs_press_next(&p, nk, sn) == 2;
        sn += 1000; nk += 25;  bool hold = vs_press_next(&p, nk, sn) == 2;      /* 2.5% - не тишина и не рост */
        sn += 1000; nk += 19;  vs_press_next(&p, nk, sn);
        sn += 1000; nk += 19;  vs_press_next(&p, nk, sn);
        sn += 1000; nk += 19;  bool down = vs_press_next(&p, nk, sn) == 1;      /* 1.9% три раза */
        sn += 1000; nk += 130; bool regrow = vs_press_next(&p, nk, sn) == 2;
        sn += 1000; nk += 10;  vs_press_next(&p, nk, sn);
        sn += 1000; nk += 10;  vs_press_next(&p, nk, sn);
        sn += 1000; nk += 10;  bool down2 = vs_press_next(&p, nk, sn) == 1;
        for (int i = 0; i < 6; i++) { sn += 1000; nk += 130; vs_press_next(&p, nk, sn); }
        bool cap5 = p.step == 5;
        for (int i = 0; i < 15; i++) { sn += 1000; nk += 10; vs_press_next(&p, nk, sn); }   /* 5 шагов * 3 с */
        check(up1 && up2 && hold && down && regrow && down2 && cap5 && p.step == 0,
              "лестница NACK: доля > 12% - шаг (1,2), 2.5% не растят, 1.9% три секунды - шаг назад, потолок 5, тихий спуск до 0");
    }
    {   /* REMB: 'REMB' в [12..15] блока, num SSRC в [16], exp|mantissa в [17..19] (не буквы «EMB») */
        u8 rp[24] = { 0x8f, 0xce, 0x00, 0x06, 0, 0, 0, 1, 0, 0, 0, 2, 'R', 'E', 'M', 'B', 1, 21, 134, 160, 0, 0, 0, 2 };
        long long bps = 0;
        bool ok = vs_remb_parse(rp, sizeof rp, &bps) && bps == 3200000;   /* mantissa 100000 << exp 5 */
        rp[12] = 'X';
        bool no_tag = !vs_remb_parse(rp, sizeof rp, &bps);
        rp[12] = 'R';
        bool shortp = !vs_remb_parse(rp, 19, &bps);
        char rw[160];
        snprintf(rw, sizeof rw, "REMB: оценка %lld бит/с из exp/mantissa (было 11 Гбит/с из букв EMB)", bps);
        check(ok && no_tag && shortp, rw);
    }
    return 0;
}
