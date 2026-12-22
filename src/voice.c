/* Голос: голосовой gateway v8, UDP (IP discovery, RTP), транспорт aead_aes256_gcm_rtpsize,
 * сквозное шифрование DAVE (libdave), Opus, микшер. Всё живёт в одном потоке и только во
 * время звонка. Правило безопасности: без установленного DAVE свой звук не отправляется. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdatomic.h>
#include <curl/curl.h>
#include <opus/opus.h>
#include <dave/dave.h>
#include <openssl/evp.h>
#include <speex/speex_preprocess.h>
#include <rnnoise.h>
#include "mc.h"
#include "plat.h"
#include "socks.c"
#ifdef ASTRA_VIDEO
#include "golive.h"
#include "share.h"
#include "cam.h"
static void cam_main_chores(void);              /* voice_cam.c */
#define VS_PT_H264 105                           /* трансляция: H264 и его RTX — нумерация официального клиента */
#define VS_PT_RTX 106                            /* (AV1 101/102, H265 103/104, H264 105/106, VP8 107/108) */
#endif                               /* SOCKS5 UDP для VLESS: static, отдельно не компилируется */

PlatWake *g_wake;

#define FRAME 960                                /* 20 мс при 48 кГц */
#define MAX_SRC 24
#define FIFO_FRAMES (48000 / 4)                  /* до 250 мс на говорящего */
#define PREBUF (48000 * 40 / 1000)               /* 40 мс перед началом воспроизведения */

static const unsigned char SILENCE[3] = { 0xF8, 0xFF, 0xFE };

/* ======================= общее состояние (под мьютексом) ======================= */
typedef struct { u64 user; float vol; } Vol;
static struct {
    PlatMutex *mu;
    VoiceStatus st;
    char session[96];
    char token[128];
    char endpoint[160];
    bool have_session, have_server;
    PlatThread *thr;
    PlatWake *cmd;
    atomic_bool stop;
    atomic_bool mute, deaf, ptt;
    atomic_int vad_db;
    atomic_bool need_leave;                     /* поток упал: главный поток скажет Discord, что мы вышли */
    atomic_bool need_rejoin;                    /* RESUME не принят: войти заново через gateway (op 4) */
    atomic_bool vl_fail;                        /* голос не прошёл через туннель: сообщить vless.c из главного потока */
    bool via_vless;                             /* звонок поднят через туннель */
    int rejoins;                                /* повторных входов подряд без успеха */
    atomic_int last_vclose;                     /* код закрытия голосового ws (для сообщения об ошибке) */
    char gw_sess[96];                           /* сессия gateway, в которой отправлен op 4 */
    Vol vols[64]; int nvols;
    Vol svol[64]; int nsvol;                    /* звук трансляций (демок): отдельно от голоса участника */
    char dev[2][96];                            /* №140: выбранные устройства (0 — микрофон, 1 — вывод); "" — как в O */
    VoiceStats stats;                           /* ревью 17: снимок счётчиков (под mu) */
    atomic_int dev_gen;                         /* смена устройства: поток звонка переоткрывает звук */
    atomic_int call_level;                      /* уровень микрофона в звонке (0..100) — для теста микрофона */
    atomic_int ptt_vk;                          /* №141: клавиша рации (0 — по-старому, F8 переключает) */
    atomic_bool hpf_off;                        /* №143: фильтр 90 Гц выключен */
    atomic_int ns_mode;                         /* шумоподавление: NS_* (по умолчанию NS_OFF) */
    atomic_bool vad_auto;                       /* №142: авточувствительность */
    atomic_int vad_auto_db;
} V;
static void mt_stop_thread(void);
/* selftest: по умолчанию звук не открывается вовсе (индикатор микрофона не загорается);
 * настоящие устройства — только при ST_REALAUDIO=1 (g_audio_fake ставит selftest). */
bool g_audio_fake;
static Audio *vopen(const char *mic, const char *out, char *err, size_t errn) {
    if (g_audio_fake) { snprintf(err, errn, ui_tr("фиктивное устройство (selftest без ST_REALAUDIO=1)")); return NULL; }
    return audio_open(mic, out, err, errn);
}
/* имена для audio_open: выбранные в настройках, иначе из командной строки (--mic/--out) */
static void dev_hints(char *mic, char *out) {
    mutex_lock(V.mu);
    snprintf(mic, 96, "%s", V.dev[0][0] ? V.dev[0] : O.mic ? O.mic : "");
    snprintf(out, 96, "%s", V.dev[1][0] ? V.dev[1] : O.out ? O.out : "");
    mutex_unlock(V.mu);
}

/* Нулевое логирование: без своего приёмника libdave пишет журнал MLS в std::cout. */
static void dave_log_noop(DAVELoggingSeverity sev, const char *file, int line, const char *msg) {
    (void)sev; (void)file; (void)line; (void)msg;
}
void voice_init(void) {
    V.mu = mutex_new();
    V.cmd = wake_new();
    atomic_store(&V.vad_db, -45);
    daveSetLogSinkCallback(dave_log_noop);
}

static _Thread_local bool t_stream;             /* этот поток — соединение трансляции (не трогает статус звонка) */
static struct { char host[128]; int port, curl_rc, ws_close; } g_vdiag;   /* звонок: куда шли и чем кончилось (без секретов) */
void voice_diag(char *host, size_t n, int *port, int *curl_rc, int *ws_close) {
    snprintf(host, n, "%s", g_vdiag.host);
    *port = g_vdiag.port; *curl_rc = g_vdiag.curl_rc; *ws_close = g_vdiag.ws_close;
}
#ifdef ASTRA_VIDEO
static atomic_uint vs_ops[40];                  /* трансляция: сколько пришло сообщений шлюза по номеру op (livetest) */
#endif
#ifdef ASTRA_VIDEO
static _Thread_local bool t_watch;              /* этот поток — зритель чужой трансляции */
#include <stdarg.h>
#endif
void win_log(const char *fmt, ...);              /* plat_win.c: журнал окна (winlog.flag рядом с exe) */
static void status_set(VoicePhase ph, const char *err) {
#ifdef ASTRA_VIDEO
    if (t_watch) { golive_wstatus((int)ph, err); return; }
    if (t_stream) { golive_vstatus((int)ph, err); return; }
#endif
    mutex_lock(V.mu);
    V.st.phase = ph;
    if (err) snprintf(V.st.error, sizeof V.st.error, "%s", err);
    else if (ph != VS_FAILED) V.st.error[0] = 0;
    mutex_unlock(V.mu);
    wake_signal(g_wake);
}
static void maybe_start(void);
static void voice_rejoin(void);
static void voice_settings_touch(void);
static void voice_settings_tick(void);
/* Служебные дела главного потока по сигналам голосового (голосовой поток не трогает net.c и vless.c). */
static void voice_main_chores(void) {
    voice_settings_tick();                       /* отложенная запись настроек голоса */
    if (atomic_exchange(&V.vl_fail, false)) vless_report_failure(ui_tr("голос"));
#ifdef ASTRA_VIDEO
    cam_main_chores();                           /* self_video на основном шлюзе */
    if (V.st.phase == VS_IDLE || V.st.phase == VS_FAILED) cam_on_voice_end();   /* звонка нет — камера выключается */
#endif
    /* голосовой поток упал: сообщаем Discord о выходе, иначе для других мы «висим» в канале */
    if (atomic_exchange(&V.need_leave, false) && !O.demo) gw_voice_state(V.st.guild_id, 0, false, false);
    if (O.demo || V.st.phase == VS_IDLE) return;
    if (atomic_exchange(&V.need_rejoin, false)) { voice_rejoin(); return; }
    /* gateway переподключился с НОВОЙ сессией (обрыв сети, не удался его RESUME): прежний op 4 мог уйти
     * в мёртвое соединение, а голосовая сессия привязана к старой — входим в канал заново */
    if (V.st.phase != VS_FAILED && S.ready && S.session_id && V.gw_sess[0] && strcmp(S.session_id, V.gw_sess)) {
        V.rejoins = 0;
        ui_notice(ui_tr("связь с Discord восстановлена: голос входит в канал заново"));
        voice_rejoin();
        return;
    }
    VlessState vl = vless_state();
    /* ждали подъёма туннеля — пробуем снова */
    if (V.st.phase == VS_WAITING && !V.thr && vl != VL_STARTING) { maybe_start(); return; }
    /* туннель включили или пользователь явно выключил его посреди звонка: голос перезаходит по-новому,
     * чтобы не остаться напрямую при включённом VLESS */
    if (V.thr && V.st.phase != VS_FAILED && ((vl == VL_UP && !V.via_vless) || (vl == VL_OFF && V.via_vless))) {
        ui_notice(vl == VL_UP ? ui_tr("голос переподключается через VLESS") : ui_tr("голос переподключается напрямую"));
        V.rejoins = 0;
        voice_rejoin();
    }
}
void voice_status(VoiceStatus *out) {
    if (!V.mu) { memset(out, 0, sizeof *out); return; }
    static bool busy;                           /* voice_rejoin -> voice_join может снова спросить статус */
    if (!busy) { busy = true; voice_main_chores(); busy = false; }
    if (V.st.phase == VS_CONNECTED) V.rejoins = 0;
    mutex_lock(V.mu);
    *out = V.st;
    out->self_mute = atomic_load(&V.mute);
    out->self_deaf = atomic_load(&V.deaf);
    mutex_unlock(V.mu);
}
float voice_get_volume(u64 user) {
    float v = 1.0f;
    if (!V.mu) return v;
    mutex_lock(V.mu);
    for (int i = 0; i < V.nvols; i++) if (V.vols[i].user == user) v = V.vols[i].vol;
    mutex_unlock(V.mu);
    return v;
}
void voice_set_volume(u64 user, float vol) {
    if (vol < 0) vol = 0;
    if (vol > 2.0f) vol = 2.0f;
    mutex_lock(V.mu);
    int i;
    for (i = 0; i < V.nvols && V.vols[i].user != user; i++) {}
    if (i == V.nvols && V.nvols < 64) V.nvols++;
    if (i < 64) V.vols[i] = (Vol){ user, vol };
    mutex_unlock(V.mu);
    voice_settings_touch();
    ui_notice(ui_tr("громкость %s: %d%%"), user_name(user), (int)(vol * 100 + 0.5f));
}
/* Звук трансляции (демки): свой ключ. В оригинальном Discord у потока свой ползунок — выключили демку,
 * голос автора в звонке остался. Общего с voice_get_volume здесь ничего нет. */
float voice_stream_volume(u64 user) {
    float v = 1.0f;
    if (!V.mu) return v;
    mutex_lock(V.mu);
    for (int i = 0; i < V.nsvol; i++) if (V.svol[i].user == user) v = V.svol[i].vol;
    mutex_unlock(V.mu);
    return v;
}
void voice_set_stream_volume(u64 user, float vol) {
    if (vol < 0) vol = 0;
    if (vol > 2.0f) vol = 2.0f;
    mutex_lock(V.mu);
    int i;
    for (i = 0; i < V.nsvol && V.svol[i].user != user; i++) {}
    if (i == V.nsvol && V.nsvol < 64) V.nsvol++;
    if (i < 64) V.svol[i] = (Vol){ user, vol };
    mutex_unlock(V.mu);
    voice_settings_touch();
    ui_notice(ui_tr("звук трансляции: %d%%"), (int)(vol * 100 + 0.5f));
}
void voice_vad_adjust(int d) {
    int v = atomic_load(&V.vad_db) + d;
    if (v < -70) v = -70;
    if (v > -10) v = -10;
    atomic_store(&V.vad_db, v);
    voice_settings_touch();
}
int voice_vad_db(void) { return atomic_load(&V.vad_auto) ? atomic_load(&V.vad_auto_db) : atomic_load(&V.vad_db); }
void voice_vad_auto(bool on) { if (on && !atomic_load(&V.vad_auto)) atomic_store(&V.vad_auto_db, atomic_load(&V.vad_db)); atomic_store(&V.vad_auto, on); voice_settings_touch(); }
bool voice_vad_is_auto(void) { return atomic_load(&V.vad_auto); }
void voice_ptt_bind(int vk) { atomic_store(&V.ptt_vk, vk > 0 && vk < 256 ? vk : 0); voice_settings_touch(); }
int voice_ptt_bound(void) { return atomic_load(&V.ptt_vk); }
void voice_ptt(bool down) { atomic_store(&V.ptt, down); }

/* ======================= голосовой поток ======================= */
typedef struct {
    u32 ssrc;
    u64 user;
    OpusDecoder *dec;
    DAVEDecryptorHandle dd;
    int16_t *fifo;                               /* стерео, кольцо FIFO_FRAMES кадров */
    int rd, n;
    bool playing;
    int plc_run;                                 /* кадров подряд досочинено (PLC) при недоборе в микшере */
    int prebuf;                                  /* доп. запас старта после обрывов (узкое место сети): до 120 мс */
    u8 pend[1500]; int pend_n; u16 pend_seq; i64 pend_until;   /* забежавший вперёд пакет ждёт пропущенный (до 40 мс) */
    VoiceSrcStats st;                           /* ревью 17: счётчики источника */
    int fade_in;                                 /* сэмплов осталось до полной громкости после паузы */
    bool quiet;                                  /* ревью 18 М1: говорящий прислал кадр тишины — конец фразы, PLC не нужен */
    int16_t *pcm;                                /* ревью 18 М3: рабочий буфер декодера (общий, VW.pcm), 5760 стерео-кадров */
    u16 last_seq;
    bool have_seq;
    i64 last_pkt, last_voice;
    /* дрейф часов автора против наших: метка RTP и время прихода первого/последнего пакета */
    u32 tk_ts0, tk_ts; i64 tk_at0, tk_at; bool tk_have;
} Src;

typedef struct {
    /* параметры */
    u64 server_id, channel_id, me;
    u64 ident_ch;                                /* v9 identify: channel_id (= rtc_channel_id); channel_id выше — DAVE-группа */
    char session[96], token[128], host[128], path[160];   /* path — маршрут из endpoint, если сервер его прислал */
    bool demo;
    /* соединения */
    CURL *ws;
    SockWait *ws_wait;
    intptr_t udp;
    SockWait *udp_wait;
    unsigned char addr[16];
    Audio *au;
    /* протокол */
    i64 hb_interval, next_hb, hb_sent;
    bool hb_acked;
    int last_seq;
    u32 ssrc;
    bool session_ready;
    unsigned char key[32];
    EVP_CIPHER_CTX *enc, *dec;
    u32 nonce;
    u16 rtp_seq;
    u32 rtp_ts;
    Buf in;
    /* DAVE */
    DAVESessionHandle dave;
    DAVEEncryptorHandle denc;
    u16 dave_ver, dave_pending;
    bool dave_ready, dave_on;
    double vf_cur, vf_floor; int vf_n; bool vf_init;   /* №142: авточувствительность — состояние звонка (ревью 14 М2) */
    double hp_x1, hp_x2, hp_y1, hp_y2;          /* №143: состояние фильтра 90 Гц */
    int ns_cur;                                 /* шумоподавление: что создано сейчас (NS_*) */
    SpeexPreprocessState *ns_sp[2];             /* SpeexDSP: две половины кадра по 480 (своё состояние на поток) */
    DenoiseState *ns_rn;
    int ns_kb;                                  /* память состояния, КБ */
    long long ns_us, cpu_us0, wall_us0;         /* учёт времени за секунду */
    i64 last_tick; int min_q; u32 tick_hist[6]; i64 next_stats;   /* ревью 17: такт и запас вывода */
    u64 users[64]; int nusers;
    /* звук */
    OpusEncoder *encd;
    Src src[MAX_SRC]; int nsrc;
    struct { u32 ssrc; u64 user; } smap[64]; int nsmap;   /* SSRC -> участник (op 5), живёт дольше слота */
    i64 next_gc;
    u32 pub_hash;
    bool talking;
    int trailing;
    i64 talk_until;
    bool marker;
    i64 next_frame;
    i64 next_status, next_ka;
    float level;
    /* темп звука по реальному времени: защита от устройств, которые отдают/берут данные без меры */
    i64 t_audio;
    i64 cap_frames, out_frames;
    bool throttled;
    /* демо */
    double phase;
    /* туннель VLESS: копии, сделанные главным потоком при старте (vless.c не зовём из этого потока) */
    bool via_socks;
    char proxy[300];                             /* CURLOPT_PROXY: "" — без прокси (и без переменных окружения) */
    char sx_ip[64], sx_user[160], sx_pass[160];
    int sx_port;
    Socks sx;
    SockWait *sx_wait;
    /* переподключение WebSocket (op 7 RESUME) */
    bool ws_dead;                                /* соединение потеряно, разбор — в цикле */
    int ws_close;                                /* код закрытия; 0 — сетевой обрыв */
    bool resuming;                               /* ждём Hello, чтобы послать RESUME */
    int rc_try;
    i64 rc_at, rc_start, rc_conn;
    /* буферы микшера и приёма WebSocket (121 КБ): живут только в звонке (раньше — статические, всегда) */
    int32_t *mix_acc;                            /* 4800 стерео-кадров */
    int16_t *pcm;                                /* декодер источников, 5760 стерео-кадров (раньше — три static) */
    int16_t *mix_out;
    char *ws_buf;                                /* VW_WSBUF байт */
    atomic_bool *stopf;                          /* флаг выхода этого соединения: &V.stop (звонок) или поток трансляции */
    int vport;                                   /* порт из endpoint (0/80/443 — в URL не пишется, как раньше) */
    int last_curl;                               /* код curl последней неудачной попытки WebSocket (диагностика) */
#ifdef ASTRA_VIDEO
    bool stream;                                 /* соединение трансляции экрана (voice_stream.c) */
    bool watch;                                  /* соединение зрителя чужой трансляции (stream тоже true) */
    u32 wvssrc; u64 wuser;                       /* зритель: видео-SSRC и автор трансляции (op 12) */
    u64 wauthor;                                 /* зритель: автор из ключа потока — чужие op 12 мимо */
    bool wwide;                                  /* зритель: в op 1 — широкий набор кодеков (после отката) */
    struct WVid *wv;                             /* зритель: видео (сборка, DAVE, декодер) — voice_stream.c */
    struct WVTw *tw;                             /* зритель: TWCC-фидбек против зажима битрейта — voice_stream.c */
    u32 vssrc, vrtx, vts;
    u16 vseq;
    long long vsent, vbytes, vdave_ok, vdave_fail, vpli, vnack, vrtx_sent;
    u16 vrtx_seq;
    i64 next_sr;
    /* камера в основном соединении (voice_cam.c) */
    int cam_gen;                                 /* какое состояние камеры уже объявлено op 12 */
    bool cam_op12;                               /* op 12 с включённой камерой отправлен */
    bool vcodec_ok;                              /* op 4/14: видеокодек сессии — H264 (иначе камера не уходит) */
    void *chist;                                 /* история своего видео для RTX */
    i64 cam_next_rx;
#endif
} VW;
#define VW_WSBUF 16384                          /* приём кусками: сообщение больше — склеивается в w->in (было 64 КБ на соединение) */
#ifdef ASTRA_VIDEO
static void wv_ratchet(VW *w);                   /* voice_stream.c: ключ DAVE автора -> дешифратор видео */
static void wv_pass(VW *w, bool on);             /* переходный режим дешифратора видео */
static void wv_twcc_rx(VW *w, const unsigned char *plain, int ext_bytes, u32 ssrc, int plen);   /* TWCC: ингест после расшифровки ext */
/* voice_cam.c: камера в основном соединении */
static void vrx(VW *w, const unsigned char *b, int k);
static void cam_tick(VW *w);
static void cam_vw_end(VW *w);
static void crx_op12(VW *w, const cJSON *d);
static void crx_remove_user(VW *w, u64 user);
static void crx_ratchet_all(VW *w);
static void crx_pass(VW *w, bool on);
#endif

static void vw_error(VW *w, const char *msg) {
    win_log("vw error: %s", msg ? msg : "?");
    status_set(VS_FAILED, msg);
    if (!t_stream) atomic_store(&V.need_leave, true);
    atomic_store(w->stopf, true);
}
/* Сбой, который при VLESS означает «через туннель не идёт»: сообщить vless.c (из главного потока). */
static void vw_net_error(VW *w, const char *direct, const char *tunnel) {
    if (w->via_socks) atomic_store(&V.vl_fail, true);
    vw_error(w, w->via_socks ? tunnel : direct);
}

/* ---------- UDP: напрямую или через SOCKS5 туннеля ---------- */
static void vudp_send(VW *w, const void *p, size_t n) {
    if (w->udp < 0) return;
    if (!w->via_socks) { udp_send(w->udp, p, n, w->addr); return; }
    /* при VLESS — только на локальное реле; без живого UDP ASSOCIATE не отправляется ничего */
    unsigned char b[1600];
    int k = socks_wrap(&w->sx, p, n, b, sizeof b);
    if (k > 0) udp_send(w->udp, b, (size_t)k, w->sx.relay);
}
/* Принять датаграмму; данные — в начале buf. -1 — больше нет. 0 — отброшена, читать дальше. */
static int vudp_recv(VW *w, unsigned char *buf, int cap) {
    unsigned char from[16];
    int k = udp_recv(w->udp, buf, (size_t)cap, from);
    if (k < 0) return k;
    /* только от голосового сервера (через VLESS — от локального реле): чужая датаграмма отбрасывается до разбора */
    if (!udp_same(from, w->via_socks ? w->sx.relay : w->addr)) return 0;
    if (!w->via_socks) return k;
    int off = socks_unwrap(&w->sx, buf, k);
    if (off < 0) return 0;
    memmove(buf, buf + off, (size_t)(k - off));
    return k - off;
}

/* ---------- WebSocket ---------- */
static bool ws_send(VW *w, unsigned flags, const void *data, size_t n) {
    if (!w->ws || w->ws_dead) return false;      /* переподключаемся: служебное сообщение не нужно */
    size_t off = 0;
    int spins = 0;
    while (off < n) {
        size_t sent = 0;
        CURLcode rc = curl_ws_send(w->ws, (const char *)data + off, n - off, &sent, 0, off ? CURLWS_CONT | (flags & ~(unsigned)(CURLWS_TEXT | CURLWS_BINARY)) : flags);
        if (rc == CURLE_AGAIN) { if (++spins > 100) break; plat_sleep_ms(2); continue; }
        if (rc != CURLE_OK) break;
        off += sent;
    }
    if (off < n) { w->ws_dead = true; w->ws_close = 0; return false; }   /* разберётся цикл: переподключение */
    return true;
}
static void ws_text(VW *w, const char *s) { ws_send(w, CURLWS_TEXT, s, strlen(s)); }
static void ws_bin(VW *w, u8 op, const void *p, size_t n) {
    unsigned char *b = xmalloc(n + 1);
    b[0] = op;
    memcpy(b + 1, p, n);
    ws_send(w, CURLWS_BINARY, b, n + 1);
    free(b);
}

/* ---------- DAVE ---------- */
static void dave_fail(const char *src, const char *reason, void *ud) { (void)src; (void)reason; (void)ud; }
static void me_str(VW *w, char *b, size_t n) { snprintf(b, n, "%llu", (unsigned long long)w->me); }
static void dave_add_user(VW *w, u64 u) {
    for (int i = 0; i < w->nusers; i++) if (w->users[i] == u) return;
    if (w->nusers < 64) w->users[w->nusers++] = u;
}
static void dave_init(VW *w, u16 ver) {
    if (!w->dave) w->dave = daveSessionCreate(NULL, "", dave_fail, NULL);
    if (!w->denc) w->denc = daveEncryptorCreate();
    if (!w->dave || !w->denc) return;
    char me[24];
    me_str(w, me, sizeof me);
    daveSessionReset(w->dave);
    daveSessionInit(w->dave, ver, w->channel_id, me);
    w->dave_ver = w->dave_pending = ver;
    w->dave_ready = false;
    dave_add_user(w, w->me);
}
static void dave_send_kp(VW *w) {
    uint8_t *kp = NULL;
    size_t n = 0;
    daveSessionGetMarshalledKeyPackage(w->dave, &kp, &n);
    if (kp && n) ws_bin(w, 26, kp, n);
    if (kp) daveFree(kp);
}
static int dave_ids(VW *w, char ids[][24], const char **ptrs) {
    for (int i = 0; i < w->nusers; i++) {
        snprintf(ids[i], 24, "%llu", (unsigned long long)w->users[i]);
        ptrs[i] = ids[i];
    }
    return w->nusers;
}
static void dave_set_ratchet(VW *w, Src *s) {
    if (!w->dave || !s->user) return;
    if (!s->dd) s->dd = daveDecryptorCreate();
    if (!s->dd) return;
    char u[24];
    snprintf(u, sizeof u, "%llu", (unsigned long long)s->user);
    DAVEKeyRatchetHandle r = daveSessionGetKeyRatchet(w->dave, u);
    if (r) { daveDecryptorTransitionToKeyRatchet(s->dd, r); daveKeyRatchetDestroy(r); }
}
static void dave_apply_receive(VW *w) {
    for (int i = 0; i < w->nsrc; i++) dave_set_ratchet(w, &w->src[i]);
#ifdef ASTRA_VIDEO
    if (w->watch) wv_ratchet(w);
    if (!w->stream) crx_ratchet_all(w);         /* камеры участников */
#endif
}
static void dave_execute(VW *w) {
    w->dave_ver = w->dave_pending;
    if (w->dave_ver == 0) { w->dave_on = false; w->dave_ready = false; return; }
    if (!w->dave_ready) return;
    w->dave_ready = false;
    char me[24];
    me_str(w, me, sizeof me);
    DAVEKeyRatchetHandle r = daveSessionGetKeyRatchet(w->dave, me);
    if (r) {
        daveEncryptorSetKeyRatchet(w->denc, r);
#ifdef ASTRA_VIDEO
        if (w->stream) {
            daveEncryptorAssignSsrcToCodec(w->denc, w->vssrc, DAVE_CODEC_H264);
            daveEncryptorAssignSsrcToCodec(w->denc, w->ssrc, DAVE_CODEC_OPUS);   /* звук трансляции (audio_ssrc) */
        } else if (w->vssrc) daveEncryptorAssignSsrcToCodec(w->denc, w->vssrc, DAVE_CODEC_H264);   /* своя камера */
#endif
        daveEncryptorAssignSsrcToCodec(w->denc, w->ssrc, DAVE_CODEC_OPUS);
        daveKeyRatchetDestroy(r);
    }
    w->dave_on = daveEncryptorHasKeyRatchet(w->denc);
    /* вернулись на DAVE: переходный режим «без шифрования» у дешифраторов выключается */
    for (int i = 0; i < w->nsrc; i++) if (w->src[i].dd) daveDecryptorTransitionToPassthroughMode(w->src[i].dd, false);
#ifdef ASTRA_VIDEO
    if (w->watch) wv_pass(w, false);
    if (!w->stream) crx_pass(w, false);
#endif
}
static void send_tid(VW *w, int op, int tid) {
    char b[80];
    snprintf(b, sizeof b, "{\"op\":%d,\"d\":{\"transition_id\":%d}}", op, tid);
    ws_text(w, b);
}

/* ---------- источники звука ---------- */
static void src_free(Src *s);
static Src *src_get(VW *w, u32 ssrc, u64 user) {
    for (int i = 0; i < w->nsrc; i++) if (w->src[i].ssrc == ssrc) {
        if (user && w->src[i].user != user) { w->src[i].user = user; dave_set_ratchet(w, &w->src[i]); }
        return &w->src[i];
    }
    if (w->nsrc == MAX_SRC) {
        /* все слоты заняты: вытесняем того, кто молчит дольше всех (сначала безымянные) */
        int v = 0;
        for (int i = 1; i < w->nsrc; i++) {
            bool a = w->src[i].user == 0, b = w->src[v].user == 0;
            if (a != b ? a : w->src[i].last_pkt < w->src[v].last_pkt) v = i;
        }
        src_free(&w->src[v]);
        w->src[v] = w->src[--w->nsrc];
    }
    int err;
    OpusDecoder *d = opus_decoder_create(48000, 2, &err);
    if (err != OPUS_OK) return NULL;
    Src *s = &w->src[w->nsrc++];
    memset(s, 0, sizeof *s);
    s->ssrc = ssrc;
    s->user = user;
    if (!user) for (int i = 0; i < w->nsmap; i++) if (w->smap[i].ssrc == ssrc) s->user = w->smap[i].user;
    s->dec = d;
    s->fifo = xmalloc(FIFO_FRAMES * 2 * sizeof(int16_t));
    if (!w->pcm) w->pcm = xmalloc(5760 * 2 * sizeof(int16_t));
    s->pcm = w->pcm;
    s->last_pkt = now_ms();
    dave_set_ratchet(w, s);
    return s;
}
static void src_free(Src *s) {
    if (s->dec) opus_decoder_destroy(s->dec);
    if (s->dd) daveDecryptorDestroy(s->dd);
    free(s->fifo);
    memset(s, 0, sizeof *s);
}
static void src_remove_user(VW *w, u64 user) {
    for (int i = w->nsmap - 1; i >= 0; i--) if (w->smap[i].user == user) w->smap[i] = w->smap[--w->nsmap];
    for (int i = w->nsrc - 1; i >= 0; i--) if (w->src[i].user == user) { src_free(&w->src[i]); w->src[i] = w->src[--w->nsrc]; }
    for (int i = 0; i < w->nusers; i++) if (w->users[i] == user) { w->users[i] = w->users[--w->nusers]; break; }
}
static void src_trim(Src *s);
static void src_drop(Src *s);
static void fifo_push(Src *s, const int16_t *pcm, int frames) {
    while (s->n + frames > FIFO_FRAMES && s->n >= 48 * 120 + FRAME) src_trim(s);   /* переполнение — 20 мс с перекрёстной склейкой */
    while (s->n + frames > FIFO_FRAMES && s->n >= FRAME + 120) src_drop(s);       /* ревью 18 М2: залп больше кольца — тоже кадрами */
    for (int i = 0; i < frames; i++) {
        if (s->n == FIFO_FRAMES) { s->rd = (s->rd + 1) % FIFO_FRAMES; s->n--; }   /* выкидываем старое: не копим задержку */
        int wi = (s->rd + s->n) % FIFO_FRAMES;
        s->fifo[wi * 2] = pcm[i * 2];
        s->fifo[wi * 2 + 1] = pcm[i * 2 + 1];
        s->n++;
    }
}

/* ---------- RTP ---------- */
static bool gcm(EVP_CIPHER_CTX *c, bool enc, const unsigned char *key, const unsigned char iv[12],
                const unsigned char *aad, int aadn, const unsigned char *in, int n, unsigned char *out, unsigned char tag[16]) {
    int l = 0;
    if (enc) {
        if (!EVP_EncryptInit_ex(c, EVP_aes_256_gcm(), NULL, key, iv)) return false;
        if (!EVP_EncryptUpdate(c, NULL, &l, aad, aadn)) return false;
        if (n && !EVP_EncryptUpdate(c, out, &l, in, n)) return false;
        if (!EVP_EncryptFinal_ex(c, out + l, &l)) return false;
        return EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_GET_TAG, 16, tag) == 1;
    }
    if (!EVP_DecryptInit_ex(c, EVP_aes_256_gcm(), NULL, key, iv)) return false;
    if (!EVP_DecryptUpdate(c, NULL, &l, aad, aadn)) return false;
    if (n && !EVP_DecryptUpdate(c, out, &l, in, n)) return false;
    if (EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_SET_TAG, 16, tag) != 1) return false;
    return EVP_DecryptFinal_ex(c, out + l, &l) > 0;
}
static void rtp_send(VW *w, const unsigned char *payload, int n) {
    if (w->udp < 0 || !w->session_ready || n <= 0 || n > 1300) return;
    unsigned char pkt[12 + 1400 + 20];
    pkt[0] = 0x80;
    pkt[1] = w->marker ? 0xF8 : 0x78;
    w->marker = false;
    pkt[2] = (unsigned char)(w->rtp_seq >> 8); pkt[3] = (unsigned char)w->rtp_seq;
    pkt[4] = (unsigned char)(w->rtp_ts >> 24); pkt[5] = (unsigned char)(w->rtp_ts >> 16);
    pkt[6] = (unsigned char)(w->rtp_ts >> 8); pkt[7] = (unsigned char)w->rtp_ts;
    pkt[8] = (unsigned char)(w->ssrc >> 24); pkt[9] = (unsigned char)(w->ssrc >> 16);
    pkt[10] = (unsigned char)(w->ssrc >> 8); pkt[11] = (unsigned char)w->ssrc;
    unsigned char iv[12] = {0};
    w->nonce++;
    iv[0] = (unsigned char)(w->nonce >> 24); iv[1] = (unsigned char)(w->nonce >> 16);
    iv[2] = (unsigned char)(w->nonce >> 8); iv[3] = (unsigned char)w->nonce;
    unsigned char tag[16];
    if (!gcm(w->enc, true, w->key, iv, pkt, 12, payload, n, pkt + 12, tag)) return;
    memcpy(pkt + 12 + n, tag, 16);
    memcpy(pkt + 12 + n + 16, iv, 4);
    vudp_send(w, pkt, (size_t)(12 + n + 20));
    w->rtp_seq++;
}

static void send_opus(VW *w, const unsigned char *frame, int n) {
    /* Свой звук уходит только под сквозным шифрованием. Тишина — служебный кадр, не голос. */
    bool silence = n == 3 && !memcmp(frame, SILENCE, 3);
    if (silence) { rtp_send(w, frame, n); return; }
    if (!w->dave_on) return;
    unsigned char out[1500];
    size_t cap = daveEncryptorGetMaxCiphertextByteSize(w->denc, DAVE_MEDIA_TYPE_AUDIO, (size_t)n);
    if (cap > sizeof out) return;
    size_t wr = 0;
    if (daveEncryptorEncrypt(w->denc, DAVE_MEDIA_TYPE_AUDIO, w->ssrc, frame, (size_t)n, out, sizeof out, &wr) != DAVE_ENCRYPTOR_RESULT_CODE_SUCCESS) return;
    rtp_send(w, out, (int)wr);
}

static void src_lost(Src *s) {                  /* кадр есть, но звука нет (ошибка расшифровки) — PLC вместо дыры */
    int16_t *pcm = s->pcm;
    if (!s->playing && !s->n) return;
    int k = opus_decode(s->dec, NULL, 0, pcm, FRAME, 0);
    if (k > 0) { fifo_push(s, pcm, k); s->st.plc++; }
}
/* кадр Opus источника -> его кольцо PCM. Потерянные (gap) — силами Opus (PLC), не больше 5. */
static void src_decode(Src *s, const unsigned char *frame, int fn, int gap, i64 now) {
    int16_t *pcm = s->pcm;
    if (s->plc_run) gap = 0;                     /* микшер уже досочинил это время — не повторять */
    for (int g = 0; g < gap - 1 && g < 4; g++) {
        int k = opus_decode(s->dec, NULL, 0, pcm, FRAME, 0);
        if (k > 0) { fifo_push(s, pcm, k); s->st.plc++; }
    }
    if (gap > 0) {                               /* последний пропущенный — из FEC текущего пакета (если есть), иначе PLC */
        int k = opus_decode(s->dec, frame, fn, pcm, FRAME, 1);
        if (k > 0) { fifo_push(s, pcm, k); s->st.fec++; }
    }
    s->plc_run = 0;
    int k = opus_decode(s->dec, frame, fn, pcm, 5760, 0);
    if (k > 0) { fifo_push(s, pcm, k); s->last_voice = now; }
}
/* Приём по номерам RTP с переупорядочиванием: пакет, забежавший вперёд (пропущено 1..5), ждёт пропущенный
 * до 40 мс (src_pend_tick), потом пропуск досочиняется PLC. frame NULL: fn 0 — кадр потерян (PLC), fn -1 —
 * только сдвиг номера (тишина, без звука). Дубли и запоздавшие (уже сыгранные) — мимо. */
static void src_take(Src *s, u16 seq, const unsigned char *frame, int fn, int gap, i64 now) {
    s->last_seq = seq;
    if (frame) s->quiet = false;
    else if (fn < 0) s->quiet = true;            /* тишина: доиграть кольцо и плавно замолчать, без 100 мс PLC */
    if (frame) src_decode(s, frame, fn, gap, now);
    else if (fn == 0) { for (int g = 0; g <= gap && g < 5; g++) src_lost(s); }
}
static void src_pend_flush(Src *s, i64 now) {
    if (!s->pend_n) return;
    int gap = (u16)(s->pend_seq - s->last_seq) - 1;
    int n = s->pend_n;
    s->pend_n = 0;
    if (gap < 0 || gap > 32767) return;
    src_take(s, s->pend_seq, s->pend, n, gap, now);
}
static void src_pend_tick(Src *s, i64 now) { if (s->pend_n && now >= s->pend_until) src_pend_flush(s, now); }
static void src_rx(Src *s, u16 seq, const unsigned char *frame, int fn, i64 now) {
    if (!s->have_seq) { s->have_seq = true; src_take(s, seq, frame, fn, 0, now); return; }
    int d = (u16)(seq - s->last_seq);
    if (d == 0 || d > 32768) { if (d) s->st.late++; return; }   /* дубль или уже сыгранный */
    if (s->pend_n && seq == s->pend_seq) return;  /* дубль ждущего */
    if (d > 1000) {                              /* пересинхронизация */
        s->pend_n = 0;
        opus_decoder_ctl(s->dec, OPUS_RESET_STATE);
        src_take(s, seq, frame, fn, 0, now);
        return;
    }
    if (d == 1) {
        src_take(s, seq, frame, fn, 0, now);
        if (s->pend_n && s->pend_seq == (u16)(s->last_seq + 1)) src_pend_flush(s, now);   /* дождались — ждущий следом */
        return;
    }
    if (!s->pend_n && d <= 6 && frame && fn > 0 && fn <= (int)sizeof s->pend) {   /* забежал вперёд — подождать пропущенный */
        memcpy(s->pend, frame, (size_t)fn);
        s->pend_n = fn;
        s->pend_seq = seq;
        s->pend_until = now + 40;
        return;
    }
    if (s->pend_n) {                             /* ждали — дальше не ждём */
        if ((u16)(seq - s->pend_seq) < 32768) src_pend_flush(s, now);
        d = (u16)(seq - s->last_seq);
        if (d == 0 || d > 32768) return;
    }
    src_take(s, seq, frame, fn, d - 1, now);
}
static void on_rtp(VW *w, const unsigned char *b, int len) {
    if (len < 12 + 20 || !w->session_ready) return;
    if ((b[0] >> 6) != 2 || (b[1] & 0x7F) != 120) return;   /* только Opus; RTCP мимо */
    u32 ssrc = (u32)b[8] << 24 | (u32)b[9] << 16 | (u32)b[10] << 8 | b[11];
    if (ssrc == w->ssrc) return;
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
    if (!gcm(w->dec, false, w->key, iv, b, aad, b + aad, clen, plain, tag)) return;
    int end = clen;
    if (b[0] & 0x20) { if (!end || !plain[end - 1] || plain[end - 1] > end) return; end -= plain[end - 1]; }
    if (ext_words * 4 > end) return;
#ifdef ASTRA_VIDEO
    if (w->tw && ext_words) wv_twcc_rx(w, plain, ext_words * 4, ssrc, len);   /* TWCC: аудио того же транспорта (счётчик общий) */
#endif
    const unsigned char *frame = plain + ext_words * 4;
    int fn = end - ext_words * 4;
    if (fn <= 0) return;
#ifdef ASTRA_VIDEO
    Src *s = src_get(w, ssrc, w->watch ? w->wauthor : 0);   /* зритель: звук трансляции всегда от автора (ключ громкости) */
#else
    Src *s = src_get(w, ssrc, 0);
#endif
    if (!s) return;
    u16 seq = (u16)(b[2] << 8 | b[3]);
    u32 ts = (u32)b[4] << 24 | (u32)b[5] << 16 | (u32)b[6] << 8 | b[7];
    i64 now = now_ms();
    s->last_pkt = now;
    if (!s->tk_have) { s->tk_have = true; s->tk_ts0 = ts; s->tk_at0 = now; }
    s->tk_ts = ts; s->tk_at = now;
    /* Номер пакета учитываем всегда (даже без звука и при ошибке DAVE), иначе после долгого
     * разрыва все следующие пакеты казались бы «старыми» и собеседник замолкал бы надолго. */
    if (atomic_load(&V.deaf) || (fn == 3 && !memcmp(frame, SILENCE, 3))) { src_rx(s, seq, NULL, -1, now); return; }   /* только номер */
    unsigned char dout[1500];
    if (w->dave) {
        /* При сессии DAVE через дешифратор идёт КАЖДЫЙ кадр: открытый звук принимается, только если
         * libdave сама разрешила переходный режим. Иначе сервер мог бы подсунуть голос от чужого имени. */
        if (!s->dd) { dave_set_ratchet(w, s); if (!s->dd) { src_rx(s, seq, NULL, -1, now); return; } }
        size_t wr = 0;
        if (daveDecryptorDecrypt(s->dd, DAVE_MEDIA_TYPE_AUDIO, frame, (size_t)fn, dout, sizeof dout, &wr) != DAVE_DECRYPTOR_RESULT_CODE_SUCCESS) {
            s->st.dave_fail++;
            src_rx(s, seq, NULL, 0, now);        /* место кадра — PLC, без щелчка */
            return;
        }
        frame = dout;
        fn = (int)wr;
    }
    src_rx(s, seq, frame, fn, now);
}

/* ---------- микшер ---------- */
/* Ревью треска (владелец, 10.11): раньше микшер (1) писал в устройство по системным часам, а не по его
 * собственным — устройство то голодало, то переполнялось; (2) при недоборе у говорящего обрезал звук до нуля
 * и ждал 40 мс запаса — резкий обрыв = щелчок, и так каждые несколько кадров при джиттере сети. Теперь: в
 * устройстве держим OUT_TARGET по его padding; недобор — досочиняем Opus PLC (до PLC_MAX кадров, PLC сам
 * затухает), затем мягко выходим; лишнее в кольце (> JIT_MAX) — выкидываем 20 мс с перекрёстным переходом;
 * начало после паузы — плавное нарастание 5 мс. */
#define OUT_TARGET (48 * 60)
/* мягкий ограничитель: до 24000 — как есть, выше — плавно к 32767 (резкое обрезание — хруст) */
static int16_t soft_clip(int32_t x) {
    int32_t a = x < 0 ? -x : x;
    if (a <= 24000) return (int16_t)x;
    int32_t over = a - 24000;
    int32_t y = 24000 + (int32_t)((int64_t)over * 8767 / (over + 8767));
    return (int16_t)(x < 0 ? -y : y);
}
#define PLC_MAX 5
#define JIT_MAX (48 * 120)
#define FADE_N 240
static void src_trim(Src *s) {                  /* выкинуть 20 мс из начала кольца, склеив перекрёстно 2,5 мс */
    if (s->n < JIT_MAX + FRAME) return;
    src_drop(s);
}
static void src_drop(Src *s) {                  /* то же без порога запаса (переполнение кольца залпом) */
    if (s->n < FRAME + 120) return;
    for (int i = 0; i < 120; i++) {
        int a = (s->rd + i) % FIFO_FRAMES, b = (s->rd + FRAME + i) % FIFO_FRAMES;
        for (int c = 0; c < 2; c++) s->fifo[b * 2 + c] = (int16_t)((s->fifo[a * 2 + c] * (120 - i) + s->fifo[b * 2 + c] * i) / 120);
    }
    s->rd = (s->rd + FRAME) % FIFO_FRAMES;
    s->n -= FRAME;
    s->st.trims++;
}
/* want стерео-кадров источника -> acc (с громкостью vq/256); false — источник молчит */
static bool src_pull(Src *s, int32_t *acc, int want, int vq) {
    int16_t *pcm = s->pcm;
    if (!s->playing) { if (s->n >= PREBUF + s->prebuf) { s->playing = true; s->fade_in = FADE_N; s->plc_run = 0; } else return false; }
    while (s->n > JIT_MAX + FRAME) src_trim(s);
    while (s->n < want && s->plc_run < PLC_MAX && !s->quiet) {   /* недобор: досочинить, а не обрывать (но не после тишины) */
        int k = opus_decode(s->dec, NULL, 0, pcm, FRAME, 0);
        if (k <= 0) break;
        fifo_push(s, pcm, k);
        s->plc_run++;
        s->st.underruns++;
    }
    int take = s->n < want ? s->n : want;
    for (int f = 0; f < take; f++) {
        int ri = (s->rd + f) % FIFO_FRAMES;
        int g = vq;
        if (s->fade_in > 0) { g = vq * (FADE_N - s->fade_in) / FADE_N; s->fade_in--; }
        if (take < want && f >= take - FADE_N) g = g * (take - f) / FADE_N;   /* дальше пусто — плавно в тишину */
        acc[f * 2] += s->fifo[ri * 2] * g / 256;
        acc[f * 2 + 1] += s->fifo[ri * 2 + 1] * g / 256;
    }
    s->rd = (s->rd + take) % FIFO_FRAMES;
    s->n -= take;
    if (take < want) {                           /* PLC исчерпан — говорящий замолчал (или сеть просела) */
        s->playing = false;
        s->plc_run = 0;
        s->st.stops++;
        if (s->prebuf < 48 * 120) s->prebuf += 48 * 20;   /* обрыв - +20 мс к порогу старта (до 120 мс): вспышки джиттера узкого места (VPN) не рвали звук */
    }
    return true;
}
static void mix_out(VW *w) {
    if (!w->au) return;
    int queued = audio_render_queued(w->au), room = audio_render_space(w->au);
#ifdef ASTRA_VIDEO
    /* Диагностика дрейфа звука при просмотре демки: запас в кольце источника (n), порог старта (prebuf),
     * запас устройства (dev) и расхождение часов автора с нашими (skew: сколько мс «времени потока»
     * прошло сверх реального; растёт — пакеты приходят чаще, чем устройство успевает проигрывать). */
    {
        static i64 next_am;
        i64 t0 = now_ms();
        if (w->watch && t0 >= next_am) {
            next_am = t0 + 5000;
            char line[600];
            int off = snprintf(line, sizeof line, "wv amix: dev=%dms", queued / 48);
            for (int i = 0; i < w->nsrc && i < 4 && off > 0 && off < (int)sizeof line - 140; i++) {
                Src *s = &w->src[i];
                int skew = s->tk_have ? (int)((i64)(u32)(s->tk_ts - s->tk_ts0) * 1000 / 48000 - (s->tk_at - s->tk_at0)) : 0;
                off += snprintf(line + off, sizeof line - (size_t)off,
                                " [n=%dms pb=%dms play=%d trims=%u und=%u stop=%u skew=%dms]",
                                s->n / 48, s->prebuf / 48, s->playing ? 1 : 0,
                                s->st.trims, s->st.underruns, s->st.stops, skew);
            }
            win_log("%s", line);
        }
    }
#endif
    if (!w->min_q || queued / 48 < w->min_q) w->min_q = queued / 48 ? queued / 48 : 1;
    int space = OUT_TARGET - queued;            /* по часам устройства: держим ~50 мс */
    if (space > room) space = room;
    if (space > 4800) space = 4800;
    if (space <= 0) return;
    if (!w->mix_acc) w->mix_acc = xmalloc(4800 * 2 * sizeof(int32_t));
    if (!w->mix_out) w->mix_out = xmalloc(4800 * 2 * sizeof(int16_t));
    int32_t *acc = w->mix_acc;
    int16_t *out = w->mix_out;
    memset(acc, 0, (size_t)space * 2 * sizeof(int32_t));
    float vols[MAX_SRC];
#ifdef ASTRA_VIDEO
    bool is_watch = w->watch;                    /* зритель: звук демки — свой ключ (громкость трансляции) */
#else
    bool is_watch = false;
#endif
    for (int i = 0; i < w->nsrc; i++) vols[i] = is_watch ? voice_stream_volume(w->src[i].user) : voice_get_volume(w->src[i].user);
    i64 tnow = now_ms();
    for (int i = 0; i < w->nsrc; i++) src_pend_tick(&w->src[i], tnow);
    for (int i = 0; i < w->nsrc; i++) src_pull(&w->src[i], acc, space, (int)(vols[i] * 256));
    if (w->demo && !atomic_load(&V.deaf)) {
        /* тестовый тон 440 Гц, тихо, чтобы проверить вывод без сети */
        for (int f = 0; f < space; f++) {
            int v = (int)(sin(w->phase) * 2500);
            w->phase += 2 * 3.14159265358979 * 440 / 48000;
            if (w->phase > 6.283185307) w->phase -= 6.283185307;
            acc[f * 2] += v;
            acc[f * 2 + 1] += v;
        }
    }
    for (int i = 0; i < space * 2; i++) out[i] = soft_clip(acc[i]);   /* несколько говорящих и громкость > 1 — без хруста */
    audio_render_write(w->au, out, space);
}

/* ---------- кадр микрофона ---------- */
/* №143: ФВЧ 2-го порядка (Баттерворт) 90 Гц при 48 кГц, коэффициенты — RBJ */
static void hpf_run(VW *w, int16_t *s, int n) {
    static double b0, b1, b2, a1, a2;
    if (b0 == 0) {
        double w0 = 2 * 3.14159265358979 * 90 / 48000, cw = cos(w0), al = sin(w0) / (2 * 0.70710678);
        double a0 = 1 + al;
        b0 = (1 + cw) / 2 / a0; b1 = -(1 + cw) / a0; b2 = (1 + cw) / 2 / a0; a1 = -2 * cw / a0; a2 = (1 - al) / a0;
    }
    for (int i = 0; i < n; i++) {
        double x = s[i], y = b0 * x + b1 * w->hp_x1 + b2 * w->hp_x2 - a1 * w->hp_y1 - a2 * w->hp_y2;
        w->hp_x2 = w->hp_x1; w->hp_x1 = x; w->hp_y2 = w->hp_y1; w->hp_y1 = y;
        s[i] = (int16_t)(y > 32767 ? 32767 : y < -32768 ? -32768 : y);
    }
}
void voice_hpf(bool on) { atomic_store(&V.hpf_off, !on); voice_settings_touch(); }
/* ---------- шумоподавление ---------- */
#define NS_N 480                                 /* 10 мс при 48 кГц: кадр RNNoise; SpeexDSP — тем же размером */
void voice_ns_set(int mode) { atomic_store(&V.ns_mode, mode == NS_SPEEX || mode == NS_RNNOISE ? mode : NS_OFF); voice_settings_touch(); }
int voice_ns_mode(void) { return atomic_load(&V.ns_mode); }
static void ns_free(VW *w) {
    for (int i = 0; i < 2; i++) if (w->ns_sp[i]) { speex_preprocess_state_destroy(w->ns_sp[i]); w->ns_sp[i] = NULL; }
    if (w->ns_rn) { rnnoise_destroy(w->ns_rn); w->ns_rn = NULL; }
    w->ns_cur = NS_OFF;
    w->ns_kb = 0;
}
static void ns_make(VW *w, int mode) {
    size_t m0 = plat_private_bytes();
    if (mode == NS_SPEEX) {
        /* одно состояние на поток 480-сэмпловых кадров: обе половины кадра 20 мс идут через него по очереди */
        w->ns_sp[0] = speex_preprocess_state_init(NS_N, 48000);
        if (w->ns_sp[0]) {
            int on = 1, off = 0, lvl = -25;
            speex_preprocess_ctl(w->ns_sp[0], SPEEX_PREPROCESS_SET_DENOISE, &on);
            speex_preprocess_ctl(w->ns_sp[0], SPEEX_PREPROCESS_SET_NOISE_SUPPRESS, &lvl);
            speex_preprocess_ctl(w->ns_sp[0], SPEEX_PREPROCESS_SET_AGC, &off);
            speex_preprocess_ctl(w->ns_sp[0], SPEEX_PREPROCESS_SET_VAD, &off);
            speex_preprocess_ctl(w->ns_sp[0], SPEEX_PREPROCESS_SET_DEREVERB, &off);
        }
        w->ns_cur = w->ns_sp[0] ? NS_SPEEX : NS_OFF;
    } else if (mode == NS_RNNOISE) {
        w->ns_rn = rnnoise_create(NULL);        /* встроенная модель */
        w->ns_cur = w->ns_rn ? NS_RNNOISE : NS_OFF;
    }
    size_t m1 = plat_private_bytes();
    /* RNNoise — своим размером; SpeexDSP размера не сообщает: 80936 Б — сумма speex_alloc для 480 @ 48 кГц
     * (замер 10.11.2026 сборкой с OVERRIDE_SPEEX_ALLOC), если прирост частной памяти не виден */
    int d = (int)(m1 > m0 ? (m1 - m0) / 1024 : 0);
    w->ns_kb = mode == NS_RNNOISE ? rnnoise_get_size() / 1024 : d > 79 ? d : 79;
}
/* кадр 20 мс микрофона (FRAME сэмплов) — на месте */
static void ns_run(VW *w, int16_t *s) {
    int want = atomic_load(&V.ns_mode);
    if (want != w->ns_cur) { ns_free(w); if (want) ns_make(w, want); }
    if (!w->ns_cur) return;
    long long t0 = plat_now_us();
    for (int h = 0; h < FRAME; h += NS_N) {
        if (w->ns_cur == NS_SPEEX) speex_preprocess_run(w->ns_sp[0], s + h);
        else {
            float in[NS_N], out[NS_N];
            for (int i = 0; i < NS_N; i++) in[i] = s[h + i];
            rnnoise_process_frame(w->ns_rn, out, in);
            for (int i = 0; i < NS_N; i++) {
                float v = out[i];
                s[h + i] = (int16_t)(v > 32767.f ? 32767 : v < -32768.f ? -32768 : (int)lrintf(v));
            }
        }
    }
    w->ns_us += plat_now_us() - t0;
}
/* «Приглушать другие программы во время звонка»: по умолчанию выкл. (Windows приглушает их на 80 % для устройств
 * «для связи»); действует со следующего открытия устройства (вход в звонок) */
static atomic_bool g_duck_others;
void voice_duck_others(bool on) { atomic_store(&g_duck_others, on); voice_settings_touch(); }
bool voice_duck_others_on(void) { return atomic_load(&g_duck_others); }
bool voice_hpf_on(void) { return !atomic_load(&V.hpf_off); }
/* Громкость микрофона (как «Громкость микрофона» в Discord): 0..400 %, по умолчанию 100. Усиление — после
 * фильтра, шумоподавления и смены голоса, до порога активации и Opus (порог и полоса проверки видят итог).
 * Выше 100 % — мягкое ограничение вместо обрезки: громкие места не хрипят. */
static atomic_int g_mic_gain = 100;
void voice_mic_gain_set(int pct) { atomic_store(&g_mic_gain, pct < 0 ? 0 : pct > 400 ? 400 : pct); voice_settings_touch(); }
int voice_mic_gain(void) { return atomic_load(&g_mic_gain); }
void voice_mic_gain_apply(int16_t *s, int n) {
    int g = atomic_load(&g_mic_gain);
    if (g == 100) return;
    float k = g / 100.0f;
    for (int i = 0; i < n; i++) {
        float x = s[i] * k / 32768.0f;
        if (g > 100) {                           /* колено на 0,7: ниже — линейно, выше — плавно к 1,0 */
            float a = x < 0 ? -x : x;
            if (a > 0.7f) { float o = 0.7f + 0.3f * (1.0f - expf(-(a - 0.7f) / 0.3f)); x = x < 0 ? -o : o; }
        }
        int v = (int)lrintf(x * 32767.0f);
        s[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
}
static void capture_tick(VW *w) {
    if (!w->au) return;
    int16_t mono[FRAME];
    bool muted = atomic_load(&V.mute) || atomic_load(&V.deaf);
    for (;;) {
        /* не больше кадров, чем прошло времени (+2 кадра запаса) */
        if (w->cap_frames >= (now_ms() - w->t_audio) / 20 + 2) { w->throttled = true; break; }
        if (!audio_read_frame(w->au, mono)) break;
        w->cap_frames++;
        if (muted) { w->level = 0; continue; }
        if (atomic_load(&V.hpf_off) == false) hpf_run(w, mono, FRAME);   /* №143: срез ниже 90 Гц */
        {   /* шумоподавление: в режиме рации — только пока клавиша нажата */
            int pkn = atomic_load(&V.ptt_vk);
            bool ptt_mode = pkn || O.ptt;
            if (!ptt_mode || (pkn ? plat_key_down(pkn) : atomic_load(&V.ptt))) ns_run(w, mono);
        }
        voicefx_process(mono, FRAME);            /* смена голоса — до VAD и Opus (и в демо-петле) */
        voice_mic_gain_apply(mono, FRAME);       /* громкость микрофона */
        double sum = 0;
        for (int i = 0; i < FRAME; i++) sum += (double)mono[i] * mono[i];
        double rms = sqrt(sum / FRAME) / 32768.0;
        w->level = (float)rms;
        double db = rms > 0 ? 20 * log10(rms) : -100;
        atomic_store(&V.call_level, db <= -60 ? 0 : db >= 0 ? 100 : (int)((db + 60) * 100 / 60));
        i64 now = now_ms();
        int pk = atomic_load(&V.ptt_vk);
        if (atomic_load(&V.vad_auto)) {         /* №142: шумовой фон — минимум за 1,5 с, сглаженный (свой у каждого звонка) */
            if (!w->vf_n || db < w->vf_cur) w->vf_cur = db;
            if (!w->vf_init) { w->vf_floor = -60; w->vf_init = true; }
            if (++w->vf_n >= 75) { w->vf_floor = w->vf_floor * 0.7 + w->vf_cur * 0.3; w->vf_n = 0; }
            int th = (int)(w->vf_floor + 9);
            atomic_store(&V.vad_auto_db, th < -60 ? -60 : th > -20 ? -20 : th);
        }
        int vth = atomic_load(&V.vad_auto) ? atomic_load(&V.vad_auto_db) : atomic_load(&V.vad_db);
        bool voice = pk ? plat_key_down(pk) : O.ptt ? atomic_load(&V.ptt) : db > vth;
        if (voice) w->talk_until = now + (O.ptt ? 0 : 300);     /* хвост 300 мс, чтобы не рвать слова */
        bool talking = voice || now < w->talk_until;
        if (talking && !w->talking) { w->marker = true; }
        if (!talking && w->talking) w->trailing = 5;
        w->talking = talking;
        w->rtp_ts += FRAME;
        if (w->demo) {
            /* петля: свой голос — в свой же динамик через кодек, как его услышат другие */
            if (talking && w->encd) {
                unsigned char pkt[1275];
                int16_t st[FRAME * 2];
                for (int i = 0; i < FRAME; i++) st[i * 2] = st[i * 2 + 1] = mono[i];
                int n = opus_encode(w->encd, st, FRAME, pkt, sizeof pkt);
                Src *s = src_get(w, 1, w->me);
                if (n > 0 && s) {
                    int16_t pcm[FRAME * 2];
                    int k = opus_decode(s->dec, pkt, n, pcm, FRAME, 0);
                    if (k > 0) { fifo_push(s, pcm, k); s->last_voice = now; }
                }
            }
            continue;
        }
        if (!talking) {
            if (w->trailing > 0) { w->trailing--; send_opus(w, SILENCE, 3); }
            continue;
        }
        if (!w->encd) continue;
        int16_t st[FRAME * 2];
        for (int i = 0; i < FRAME; i++) st[i * 2] = st[i * 2 + 1] = mono[i];
        unsigned char pkt[1275];
        int n = opus_encode(w->encd, st, FRAME, pkt, sizeof pkt);
        if (n > 0) send_opus(w, pkt, n);
    }
}

/* ---------- голосовой gateway ---------- */
static void vw_identify(VW *w) {
    char b[700];
#ifdef ASTRA_VIDEO
    if (w->stream) {                            /* трансляция: видео */
        if (w->watch) {
            /* Зритель: как в Concord (stream_identify_payload) — v9, channel_id = rtc_channel_id,
             * без массива streams: зритель ничего не публикует. */
            snprintf(b, sizeof b,
                "{\"op\":0,\"d\":{\"server_id\":\"%llu\",\"user_id\":\"%llu\",\"channel_id\":\"%llu\",\"session_id\":\"%s\",\"token\":\"%s\","
                "\"video\":true,\"max_dave_protocol_version\":%u}}",
                (unsigned long long)w->server_id, (unsigned long long)w->me, (unsigned long long)w->ident_ch,
                w->session, w->token, (unsigned)daveMaxSupportedProtocolVersion());
            win_log("identify: sid=%llu ch=%llu watch=1 path=%s sess_len=%zu tok_len=%zu", (unsigned long long)w->server_id,
                    (unsigned long long)w->ident_ch, w->path[0] ? w->path : "-", strlen(w->session), strlen(w->token));
        } else {
            snprintf(b, sizeof b,
                "{\"op\":0,\"d\":{\"server_id\":\"%llu\",\"user_id\":\"%llu\",\"session_id\":\"%s\",\"token\":\"%s\","
                "\"video\":true,\"streams\":[{\"type\":\"screen\",\"rid\":\"100\",\"quality\":100}],\"max_dave_protocol_version\":%u}}",
                (unsigned long long)w->server_id, (unsigned long long)w->me, w->session, w->token, (unsigned)daveMaxSupportedProtocolVersion());
            win_log("identify: sid=%llu watch=0 path=%s sess_len=%zu tok_len=%zu", (unsigned long long)w->server_id,
                    w->path[0] ? w->path : "-", strlen(w->session), strlen(w->token));
        }
        ws_text(w, b);
        wipe(b, sizeof b);
        return;
    }
#endif
    snprintf(b, sizeof b,
        "{\"op\":0,\"d\":{\"server_id\":\"%llu\",\"user_id\":\"%llu\",\"session_id\":\"%s\",\"token\":\"%s\","
#ifdef ASTRA_VIDEO
        "\"video\":true,\"streams\":[{\"type\":\"video\",\"rid\":\"100\",\"quality\":100}],"   /* камера (voice_cam.c) */
#else
        "\"video\":false,"
#endif
        "\"max_dave_protocol_version\":%u}}",
        (unsigned long long)w->server_id, (unsigned long long)w->me, w->session, w->token, (unsigned)daveMaxSupportedProtocolVersion());
    ws_text(w, b);
    wipe(b, sizeof b);
}
/* op 7 RESUME: та же сессия, UDP и ключи остаются; seq_ack — последний номер от сервера */
static void vw_resume(VW *w) {
    char b[600];
    if (w->watch)                                /* v9 Resume тоже требует channel_id */
        snprintf(b, sizeof b, "{\"op\":7,\"d\":{\"server_id\":\"%llu\",\"channel_id\":\"%llu\",\"session_id\":\"%s\",\"token\":\"%s\",\"seq_ack\":%d}}",
                 (unsigned long long)w->server_id, (unsigned long long)w->ident_ch, w->session, w->token, w->last_seq);
    else
        snprintf(b, sizeof b, "{\"op\":7,\"d\":{\"server_id\":\"%llu\",\"session_id\":\"%s\",\"token\":\"%s\",\"seq_ack\":%d}}",
                 (unsigned long long)w->server_id, w->session, w->token, w->last_seq);
    ws_text(w, b);
    wipe(b, sizeof b);
}
static void vw_heartbeat(VW *w) {
    char b[96];
    snprintf(b, sizeof b, "{\"op\":3,\"d\":{\"t\":%lld,\"seq_ack\":%d}}", (long long)wall_ms(), w->last_seq);
    w->hb_acked = false;
    w->hb_sent = now_ms();
    ws_text(w, b);
}
static bool ip_discovery(VW *w, const char *ip, int port) {
    if (!udp_resolve(ip, (u16)port, w->addr)) return false;
    w->udp = udp_open();                         /* до ASSOCIATE: туннель должен знать точный порт сокета */
    if (w->udp < 0) return false;
    if (w->via_socks) {
        /* при VLESS: сначала UDP ASSOCIATE; без него UDP не уходит вовсе */
        char e[96];
        if (!socks_open_udp(&w->sx, w->sx_ip, w->sx_port, w->sx_user, w->sx_pass, ip, port, w->udp, w->stopf, e, sizeof e)) {
            if (!atomic_load(w->stopf)) {
                char m[200];                     /* VoiceStatus.error обрежет до 127 байт сам */
                snprintf(m, sizeof m, ui_tr("VLESS: UDP голоса не поднят (%s)"), e);
                vw_net_error(w, m, m);
            }
            return true;                         /* ошибка уже выставлена */
        }
        w->sx_wait = sockwait_new((intptr_t)w->sx.tcp);
    }
    unsigned char req[74] = {0};
    req[1] = 1; req[3] = 70;
    req[4] = (unsigned char)(w->ssrc >> 24); req[5] = (unsigned char)(w->ssrc >> 16);
    req[6] = (unsigned char)(w->ssrc >> 8); req[7] = (unsigned char)w->ssrc;
    w->udp_wait = sockwait_new(w->udp);
    for (int attempt = 0; attempt < 5 && !atomic_load(w->stopf); attempt++) {
        vudp_send(w, req, sizeof req);
        i64 until = now_ms() + 1000;
        while (now_ms() < until && !atomic_load(w->stopf)) {
            Waitable wt = sockwait_get(w->udp_wait);
            plat_wait(&wt, 1, 100);
            sockwait_clear(w->udp_wait);
            unsigned char r[160];
            int n;
            while ((n = vudp_recv(w, r, sizeof r)) >= 0) {
                if (n < 74 || r[0] != 0 || r[1] != 2) continue;
                char myip[65];
                memcpy(myip, r + 8, 64);
                myip[64] = 0;
                for (int i = 0; myip[i]; i++) if (!((myip[i] >= '0' && myip[i] <= '9') || myip[i] == '.' || myip[i] == ':' || (myip[i] >= 'a' && myip[i] <= 'f'))) return false;
                int myport = r[72] << 8 | r[73];
                char b[256];
                snprintf(b, sizeof b, "{\"op\":1,\"d\":{\"protocol\":\"udp\",\"data\":{\"address\":\"%s\",\"port\":%d,\"mode\":\"aead_aes256_gcm_rtpsize\"}}}", myip, myport);
#ifdef ASTRA_VIDEO
                if (w->watch) {
                    /* зритель: все кодеки, что умеем декодировать; приоритет (меньше — лучше) — по цене декодирования:
                     * H264, VP8, H265, VP9, AV1. RTX = PT + 1. Кодировать (encode) зритель ничего не будет. */
                    char c[1600];
                    int k = snprintf(c, sizeof c, "{\"op\":1,\"d\":{\"protocol\":\"udp\",\"data\":{\"address\":\"%s\",\"port\":%d,\"mode\":\"aead_aes256_gcm_rtpsize\"},"
                                     "\"codecs\":[{\"name\":\"opus\",\"type\":\"audio\",\"priority\":1000,\"payload_type\":120}", myip, myport);
                    /* набор: по умолчанию H264 + VP8, после отката — все (golive.c watch_codecs_json, golive_fallback) */
                    int m = k > 0 && k < (int)sizeof c ? watch_codecs_json(c + k, sizeof c - (size_t)k, w->wwide) : -1;
                    if (m >= 0) k += m;
                    if (m >= 0 && k < (int)sizeof c - 4) { memcpy(c + k, "]}}", 4); ws_text(w, c); }
                    return true;
                }
                if (w->stream) {
                    char c[1200];
                    snprintf(c, sizeof c, "{\"op\":1,\"d\":{\"protocol\":\"udp\",\"data\":{\"address\":\"%s\",\"port\":%d,\"mode\":\"aead_aes256_gcm_rtpsize\"},"
                             "\"codecs\":[{\"name\":\"opus\",\"type\":\"audio\",\"priority\":1000,\"payload_type\":120},"
                             "{\"name\":\"H264\",\"type\":\"video\",\"priority\":1000,\"payload_type\":%d,\"rtx_payload_type\":%d,\"encode\":true,\"decode\":true}]}}",
                             myip, myport, VS_PT_H264, VS_PT_RTX);
                    ws_text(w, c);
                    return true;
                }
                {   /* основное соединение: камера — H264 (кодируем и принимаем), VP8 — только приём */
                    char c[1200];
                    snprintf(c, sizeof c, "{\"op\":1,\"d\":{\"protocol\":\"udp\",\"data\":{\"address\":\"%s\",\"port\":%d,\"mode\":\"aead_aes256_gcm_rtpsize\"},"
                             "\"codecs\":[{\"name\":\"opus\",\"type\":\"audio\",\"priority\":1000,\"payload_type\":120},"
                             "{\"name\":\"H264\",\"type\":\"video\",\"priority\":1000,\"payload_type\":%d,\"rtx_payload_type\":%d,\"encode\":true,\"decode\":true},"
                             "{\"name\":\"VP8\",\"type\":\"video\",\"priority\":2000,\"payload_type\":%d,\"rtx_payload_type\":%d,\"encode\":false,\"decode\":true}]}}",
                             myip, myport, VS_PT_H264, VS_PT_RTX, vc_pt(VC_VP8), vc_pt(VC_VP8) + 1);
                    ws_text(w, c);
                    return true;
                }
#endif
                ws_text(w, b);
                return true;
            }
        }
    }
    return false;
}

static void vw_text(VW *w, const char *text, size_t len) {
    cJSON *j = json_parse(text, len);
    if (!j) { json_done(); return; }
    int op = (int)jint(j, "op", -1);
    const cJSON *d = jget(j, "d");
    const cJSON *sq = jget(j, "seq");
    if (cJSON_IsNumber(sq)) w->last_seq = (int)sq->valuedouble;
#ifdef ASTRA_VIDEO
    if (t_stream && op >= 0 && op < 40) atomic_fetch_add(&vs_ops[op], 1);
#endif
    switch (op) {
    case 8:
        w->hb_interval = jint(d, "heartbeat_interval", 13750);
        if (w->hb_interval < 1000) w->hb_interval = 1000;
        w->next_hb = now_ms() + w->hb_interval / 4;
        w->hb_acked = true;
        if (w->resuming) vw_resume(w); else vw_identify(w);
        break;
    case 9:                                      /* RESUMED: звонок продолжается с теми же UDP и ключами */
        if (!w->resuming) break;
        w->resuming = false;
        w->rc_try = 0;
        w->rc_start = w->rc_at = 0;
        if (!w->session_ready) status_set(VS_CONNECTING, NULL);
        else if (w->dave) status_set(w->dave_on ? VS_CONNECTED : VS_DAVE, NULL);
        else status_set(VS_CONNECTED, ui_tr("звонок без E2EE: микрофон не передаётся"));
        break;
    case 6:
        w->hb_acked = true;
        if (t_stream) break;
        mutex_lock(V.mu);
        V.st.ping = (int)(now_ms() - w->hb_sent);
        mutex_unlock(V.mu);
        break;
    case 2: {
        if (w->udp >= 0) break;                  /* повторный READY: сокет уже есть */
        w->ssrc = (u32)jint(d, "ssrc", 0);
#ifdef ASTRA_VIDEO
        {   /* трансляция и камера основного соединения: ssrc видео из streams[0] */
            const cJSON *s0 = cJSON_GetArrayItem(jget(d, "streams"), 0);
            w->vssrc = (u32)jint(s0, "ssrc", 0);
            w->vrtx = (u32)jint(s0, "rtx_ssrc", 0);
        }
#endif
        const char *ip = jstr(d, "ip");
        int port = (int)jint(d, "port", 0);
        bool mode_ok = false;
        const cJSON *m;
        cJSON_ArrayForEach(m, jget(d, "modes")) if (cJSON_IsString(m) && !strcmp(m->valuestring, "aead_aes256_gcm_rtpsize")) mode_ok = true;
        if (!mode_ok) { vw_error(w, ui_tr("сервер не поддерживает AES-GCM")); atomic_store(w->stopf, true); break; }
        if (!ip || !port || !ip_discovery(w, ip, port))
            vw_net_error(w, ui_tr("UDP не отвечает (файрвол/NAT?)"), ui_tr("VLESS: голосовой UDP не проходит через туннель (UDP на сервере выключен?)"));
        break;
    }
    case 4: {
        const char *mode = jstr(d, "mode");
        const cJSON *k = jget(d, "secret_key");
        if (!mode || strcmp(mode, "aead_aes256_gcm_rtpsize") || cJSON_GetArraySize(k) != 32) {
            vw_error(w, ui_tr("неверное описание сессии")); atomic_store(w->stopf, true); break;
        }
#ifdef ASTRA_VIDEO
        if (w->watch) {                          /* зритель: любой из объявленных; кодек кадра — по PT пакета */
            const char *vc = jstr(d, "video_codec");
            if (vc && vc_of_name(vc) < 0) { vw_error(w, ui_tr("сервер трансляции выбрал неизвестный видеокодек")); atomic_store(w->stopf, true); break; }
        } else if (w->stream) {
            const char *vc = jstr(d, "video_codec");
            if (vc && strcmp(vc, "H264")) { vw_error(w, ui_tr("сервер трансляции выбрал другой видеокодек")); atomic_store(w->stopf, true); break; }
        } else {                                 /* звонок: камера уходит только в H264 (звук — в любом случае) */
            const char *vc = jstr(d, "video_codec");
            w->vcodec_ok = !vc || !strcmp(vc, "H264");
        }
#endif
        int i = 0;
        const cJSON *x;
        cJSON_ArrayForEach(x, k) w->key[i++] = (unsigned char)x->valuedouble;
        w->session_ready = true;
        u16 dv = (u16)jint(d, "dave_protocol_version", 0);
        if (dv > 0) { dave_init(w, dv); dave_send_kp(w); status_set(VS_DAVE, NULL); }
        else status_set(VS_CONNECTED, ui_tr("звонок без E2EE: микрофон не передаётся"));
#ifdef ASTRA_VIDEO
        if (w->watch) {                          /* зритель: своих потоков нет, просим присылать видео */
            ws_text(w, "{\"op\":15,\"d\":{\"any\":100}}");
            break;
        }
        if (w->stream) {
            ShareState sh;
            share_state(&sh);
            int vw = sh.w > 0 ? sh.w : 1280, vh = sh.h > 0 ? sh.h : 720, vf = sh.fps > 0 ? sh.fps : 60;   /* как официальный: 720p60 (у оригинала замерено ровно 60 к/с) */
            char v[640];
            snprintf(v, sizeof v, "{\"op\":12,\"d\":{\"audio_ssrc\":%u,\"video_ssrc\":%u,\"rtx_ssrc\":%u,\"streams\":[{\"type\":\"video\","
                     "\"rid\":\"100\",\"ssrc\":%u,\"active\":true,\"quality\":100,\"rtx_ssrc\":%u,\"max_bitrate\":7000000,"
                     "\"max_framerate\":%d,\"max_resolution\":{\"type\":\"fixed\",\"width\":%d,\"height\":%d}}]}}",
                     (unsigned)w->ssrc, (unsigned)w->vssrc, (unsigned)w->vrtx, (unsigned)w->vssrc, (unsigned)w->vrtx, vf, vw, vh);
            ws_text(w, v);
            snprintf(v, sizeof v, "{\"op\":5,\"d\":{\"speaking\":1,\"delay\":0,\"ssrc\":%u}}", (unsigned)w->ssrc);
            ws_text(w, v);                      /* как у них: setSpeaking(true) вместе с видео */
            break;
        }
#endif
        char b[96];
        snprintf(b, sizeof b, "{\"op\":5,\"d\":{\"speaking\":1,\"delay\":0,\"ssrc\":%u}}", (unsigned)w->ssrc);
        ws_text(w, b);
        break;
    }
    case 5: {
        u64 uid = jid(d, "user_id");
        u32 ssrc = (u32)jint(d, "ssrc", 0);
        if (uid && ssrc) {
            int i;
            for (i = 0; i < w->nsmap && w->smap[i].ssrc != ssrc; i++) {}
            if (i == w->nsmap && w->nsmap < 64) w->nsmap++;
            if (i < 64) { w->smap[i].ssrc = ssrc; w->smap[i].user = uid; }
            dave_add_user(w, uid);
            src_get(w, ssrc, uid);
        }
        break;
    }
    case 11: {
        const cJSON *u;
        cJSON_ArrayForEach(u, jget(d, "user_ids")) dave_add_user(w, id_of(u));
        break;
    }
    case 18: case 20: { u64 uid = jid(d, "user_id"); if (uid) dave_add_user(w, uid); break; }
#ifdef ASTRA_VIDEO
    case 14: {                                   /* SESSION_UPDATE: кодек видео мог смениться (камера — только H264) */
        const char *vc = jstr(d, "video_codec");
        if (vc && !w->stream) w->vcodec_ok = !strcmp(vc, "H264");
        break;
    }
    case 12: {                                   /* зритель: SSRC звука и видео автора трансляции */
        if (!w->watch) { if (!w->stream) crx_op12(w, d); break; }   /* звонок: камеры участников */
        u64 uid = jid(d, "user_id");
        if (w->wauthor && uid && uid != w->wauthor) break;   /* не автор этой трансляции — его потоки не берём */
        u64 suser = uid ? uid : w->wauthor;      /* сервер мог не прислать user_id: ключ громкости — автор трансляции */
        u32 a = (u32)jint(d, "audio_ssrc", 0), v = (u32)jint(d, "video_ssrc", 0);
        if (!v) v = (u32)jint(cJSON_GetArrayItem(jget(d, "streams"), 0), "ssrc", 0);
        if (uid) { dave_add_user(w, uid); if (w->wuser != uid) { w->wuser = uid; wv_ratchet(w); } }
        if (suser && a) {
            int i;
            for (i = 0; i < w->nsmap && w->smap[i].ssrc != a; i++) {}
            if (i == w->nsmap && w->nsmap < 64) w->nsmap++;
            if (i < 64) { w->smap[i].ssrc = a; w->smap[i].user = suser; }
            src_get(w, a, suser);
        }
        if (v) { if (v != w->wvssrc) win_log("op12: video_ssrc=%u was=%u", v, w->wvssrc); w->wvssrc = v; }
        break;
    }
#endif
    case 13: {
        u64 uid = jid(d, "user_id");
        if (uid) src_remove_user(w, uid);
#ifdef ASTRA_VIDEO
        if (uid && !w->stream) crx_remove_user(w, uid);
#endif
        break;
    }
    case 21: {
        int ver = (int)jint(d, "protocol_version", 1), tid = (int)jint(d, "transition_id", 0);
        w->dave_pending = (u16)(ver < 0 ? 0 : ver);
        if (ver == 0) for (int s = 0; s < w->nsrc; s++) if (w->src[s].dd) daveDecryptorTransitionToPassthroughMode(w->src[s].dd, true);
#ifdef ASTRA_VIDEO
        if (ver == 0 && w->watch) wv_pass(w, true);
        if (ver == 0 && !w->stream) crx_pass(w, true);
#endif
        if (tid == 0) dave_execute(w); else send_tid(w, 23, tid);
        break;
    }
    case 22: dave_execute(w); break;
    case 24: {
        int epoch = (int)jint(d, "epoch", 0), ver = (int)jint(d, "protocol_version", 1);
        if (epoch == 1 && ver > 0) { dave_init(w, (u16)ver); dave_send_kp(w); }
        break;
    }
    default: break;
    }
    json_done();
}

static void vw_binary(VW *w, const unsigned char *b, size_t n) {
    if (n < 3) return;
    w->last_seq = b[0] << 8 | b[1];
    u8 op = b[2];
#ifdef ASTRA_VIDEO
    if (t_stream && op < 40) atomic_fetch_add(&vs_ops[op], 1);
#endif
    const unsigned char *p = b + 3;
    size_t pn = n - 3;
    if (!w->dave) return;
    char ids[64][24];
    const char *ptrs[64];
    switch (op) {
    case 25: daveSessionSetExternalSender(w->dave, p, pn); break;
    case 27: {
        int k = dave_ids(w, ids, ptrs);
        uint8_t *out = NULL;
        size_t on = 0;
        daveSessionProcessProposals(w->dave, p, pn, ptrs, (size_t)k, &out, &on);
        if (out && on) ws_bin(w, 28, out, on);
        if (out) daveFree(out);
        break;
    }
    case 29: case 30: {
        if (pn < 2) break;
        int tid = p[0] << 8 | p[1];
        bool ok;
        if (op == 29) {
            DAVECommitResultHandle r = daveSessionProcessCommit(w->dave, p + 2, pn - 2);
            if (r && daveCommitResultIsIgnored(r)) { daveCommitResultDestroy(r); break; }
            ok = r && !daveCommitResultIsFailed(r);
            if (r) daveCommitResultDestroy(r);
        } else {
            int k = dave_ids(w, ids, ptrs);
            DAVEWelcomeResultHandle r = daveSessionProcessWelcome(w->dave, p + 2, pn - 2, ptrs, (size_t)k);
            ok = r != NULL;
            if (r) daveWelcomeResultDestroy(r);
        }
        if (ok) {
            w->dave_ready = true;
            dave_apply_receive(w);
            if (tid == 0) dave_execute(w); else send_tid(w, 23, tid);
        } else {
            send_tid(w, 31, tid);
            dave_init(w, w->dave_ver ? w->dave_ver : 1);
            dave_send_kp(w);
        }
        break;
    }
    default: break;
    }
}

static bool vw_read_ws(VW *w) {
    if (!w->ws_buf) w->ws_buf = xmalloc(VW_WSBUF);
    char *buf = w->ws_buf;
    for (int guard = 0; guard < 256; guard++) {
        size_t got = 0;
        const struct curl_ws_frame *meta = NULL;
        CURLcode rc = curl_ws_recv(w->ws, buf, VW_WSBUF, &got, &meta);
        if (rc == CURLE_AGAIN) return true;
        if (rc != CURLE_OK || !meta) { win_log("ws recv rc=%d dead", (int)rc); w->ws_dead = true; w->ws_close = 0; return false; }   /* сетевой обрыв */
        if (meta->flags & CURLWS_CLOSE) {
            w->ws_dead = true;
            w->ws_close = got >= 2 ? ((unsigned char)buf[0] << 8 | (unsigned char)buf[1]) : 1005;
            win_log("ws close code=%d", w->ws_close);
            if (!t_stream) g_vdiag.ws_close = w->ws_close;
            return false;
        }
        if (meta->flags & (CURLWS_PING | CURLWS_PONG)) continue;
        if (got) {
            if (w->in.len + got > (4u << 20)) { vw_error(w, ui_tr("голосовой сервер прислал слишком большое сообщение")); return false; }
            buf_put(&w->in, buf, got);
        }
        if (meta->bytesleft || (meta->flags & CURLWS_CONT)) continue;
        if (w->in.len) {
            if (meta->flags & CURLWS_BINARY) vw_binary(w, (unsigned char *)w->in.p, w->in.len);
            else vw_text(w, w->in.p, w->in.len);
        }
        w->in.len = 0;
    }
    return true;
}

static bool host_ok(const char *ep, char *host, size_t n) {
    /* endpoint вида "c-xxx.discord.media:443"; принимаем только *.discord.media */
    size_t len = strcspn(ep, ":/");
    if (len == 0 || len >= n) return false;
    for (size_t i = 0; i < len; i++) {
        char c = ep[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.')) return false;
    }
    if (len <= 14 || memcmp(ep + len - 14, ".discord.media", 14)) return false;
    memcpy(host, ep, len);
    host[len] = 0;
    return true;
}

/* Маршрут из endpoint: новые узлы Discord присылают "host:port/<route>" (или "host/<route>").
 * Раньше мы его отбрасывали и собирали "/?v=8" — на таких узлах это 404, а подставленный
 * "/<server_id>" попадает не в ту RTC-сессию (identify закрывается 4006). */
static void ep_path(const char *ep, char *out, size_t n) {
    out[0] = 0;
    const char *p = strchr(ep, '/');
    if (!p) return;
    size_t i = 0;
    for (; *p && *p != '?' && *p != '#' && i + 1 < n; p++) out[i++] = *p;
    out[i] = 0;
}

static void publish(VW *w) {
    i64 now = now_ms();
    if (now < w->next_status) return;
    w->next_status = now + 200;
    mutex_lock(V.mu);
    V.st.nspeaking = 0;
    if (w->talking && !atomic_load(&V.mute) && V.st.nspeaking < 16) V.st.speaking[V.st.nspeaking++] = w->me;
    for (int i = 0; i < w->nsrc && V.st.nspeaking < 16; i++)
        if (w->src[i].user && now - w->src[i].last_voice < 300) V.st.speaking[V.st.nspeaking++] = w->src[i].user;
    V.st.mic_level = w->level;
    V.st.mic_live = w->au && !atomic_load(&V.mute) && !atomic_load(&V.deaf) && (w->dave_on || w->demo);
    V.st.dave = w->dave_on;
    if (w->dave_on && V.st.phase == VS_DAVE) V.st.phase = VS_CONNECTED;
    /* Один в канале: группе DAVE не с кем согласовывать ключи, Discord пришлёт их, когда кто-то зайдёт.
     * Считаем себя подключёнными (голос всё равно не уходит без dave_on), а при появлении собеседника
     * до установки шифрования снова показываем «Шифрование». */
    else if (w->dave && !w->dave_on && w->session_ready) {
        bool alone = w->nusers <= 1;
        if (alone && V.st.phase == VS_DAVE) V.st.phase = VS_CONNECTED;
        else if (!alone && V.st.phase == VS_CONNECTED) V.st.phase = VS_DAVE;
    }
    u32 h = (u32)V.st.phase * 31u + (u32)V.st.nspeaking * 7u + (V.st.mic_live ? 1u : 0u) + (V.st.dave ? 2u : 0u) + (u32)V.st.ping / 10u * 131u;
    for (int i = 0; i < V.st.nspeaking; i++) h = h * 33u + (u32)V.st.speaking[i];
    mutex_unlock(V.mu);
    if (h != w->pub_hash) { w->pub_hash = h; wake_signal(g_wake); }
}

static int abort_cb(void *p, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d) {
    (void)a; (void)b; (void)c; (void)d;
    return atomic_load((atomic_bool *)p) ? 1 : 0;   /* выход из звонка (или трансляции) прерывает подключение */
}

/* Подключить голосовой WebSocket (TLS + Upgrade). Через туннель — прокси из vless.c (копия в w->proxy);
 * без туннеля — пустая строка: иначе curl взял бы прокси из переменных окружения.
 * *proxy_bad — при VLESS curl не принял прокси: напрямую не подключаемся. */
/* Одна попытка подключения: новый хэндл, настройка, TLS + Upgrade. Хэндл остаётся в w->ws только при успехе. */
static CURLcode ws_open(VW *w, const char *url, long connect_timeout, bool *proxy_bad) {
    w->ws = curl_easy_init();
    if (!w->ws) return CURLE_FAILED_INIT;
    CURLcode pc = curl_easy_setopt(w->ws, CURLOPT_PROXY, w->proxy);
    if (w->via_socks && (pc != CURLE_OK || !w->proxy[0])) {
        *proxy_bad = true;
        curl_easy_cleanup(w->ws);
        w->ws = NULL;
        return CURLE_FAILED_INIT;
    }
    curl_easy_setopt(w->ws, CURLOPT_URL, url);
    curl_easy_setopt(w->ws, CURLOPT_PROTOCOLS_STR, "wss");
    /* На этой машине IPv6 без маршрута (curl -6 к discord.media висит до таймаута), а голосовые
     * и потоковые узлы Discord отдают AAAA первыми: соединение уходило в мёртвый IPv6. У голоса
     * всегда есть IPv4 — идём только по нему. */
    curl_easy_setopt(w->ws, CURLOPT_IPRESOLVE, (long)CURL_IPRESOLVE_V4);
    curl_easy_setopt(w->ws, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(w->ws, CURLOPT_SSLVERSION, (long)CURL_SSLVERSION_TLSv1_2);
    curl_easy_setopt(w->ws, CURLOPT_CONNECT_ONLY, 2L);
    curl_easy_setopt(w->ws, CURLOPT_CONNECTTIMEOUT, connect_timeout);
    curl_easy_setopt(w->ws, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(w->ws, CURLOPT_TIMEOUT, connect_timeout + 5);    /* TLS + Upgrade целиком */
    curl_easy_setopt(w->ws, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(w->ws, CURLOPT_XFERINFOFUNCTION, abort_cb);
    curl_easy_setopt(w->ws, CURLOPT_XFERINFODATA, (void *)w->stopf);
    net_set_ca(w->ws);
    CURLcode prc = curl_easy_perform(w->ws);
    if (prc != CURLE_OK) {
        curl_easy_cleanup(w->ws);
        w->ws = NULL;
    }
    return prc;
}

static bool ws_connect(VW *w, long connect_timeout, bool *proxy_bad) {
    char hp[160], url[300];
    /* Прогоны Go Live 4–5 (10.11): сервер звонка c-bom09…:2083 — порт из endpoint не 443, а мы его отбрасывали.
     * Теперь — как у трансляции: порт из endpoint, если он не 80/443 (с 80/443 URL прежний). */
    if (w->vport > 0 && w->vport != 443 && w->vport != 80) snprintf(hp, sizeof hp, "%s:%d", w->host, w->vport);
    else snprintf(hp, sizeof hp, "%s", w->host);
    if (!t_stream) { snprintf(g_vdiag.host, sizeof g_vdiag.host, "%s", w->host); g_vdiag.port = w->vport; }
    *proxy_bad = false;
    CURLcode prc = CURLE_OK;
    bool by_path = false, by_id = false;
    const int ver = t_watch ? 9 : 8;            /* зритель: v9 (channel_id в identify); звонки и своя трансляция — v8 */
    /* 1. Маршрут из endpoint — то, что прислал Discord. На новых узлах только он и верный. */
    if (w->path[0]) {
        snprintf(url, sizeof url, "wss://%s%s?v=%d", hp, w->path, ver);
        prc = ws_open(w, url, connect_timeout, proxy_bad);
        by_path = prc == CURLE_OK;
        if (!by_path && !*proxy_bad)
            win_log("ws path fail: %s%s curl=%d (%s)", w->host, w->path, (int)prc, curl_easy_strerror(prc));
    }
    bool http_err = prc == CURLE_HTTP_RETURNED_ERROR || prc == CURLE_WEIRD_SERVER_REPLY;
    /* 2. Старый путь "/?v=N": его принимают старые узлы. */
    if (!by_path && !*proxy_bad && (!w->path[0] || http_err)) {
        snprintf(url, sizeof url, "wss://%s/?v=%d", hp, ver);
        prc = ws_open(w, url, connect_timeout, proxy_bad);
        http_err = prc == CURLE_HTTP_RETURNED_ERROR || prc == CURLE_WEIRD_SERVER_REPLY;
    }
    /* 12.12: ЛС-звонок получил узел eeu.discord.media, и "/?v=8" на нём — HTTP 404 (curl 22).
     * Новые узлы принимают WebSocket по пути с id сервера: /<server_id>?v=N
     * (проверено вручную: 101 Switching Protocols и сразу op 8 Hello; v9 там тоже принимают). */
    if (!by_path && prc != CURLE_OK && !*proxy_bad && http_err && w->server_id) {
        win_log("ws retry: %s /%llu v=%d", w->host, (unsigned long long)w->server_id, ver);
        snprintf(url, sizeof url, "wss://%s/%llu?v=%d", hp, (unsigned long long)w->server_id, ver);
        prc = ws_open(w, url, connect_timeout, proxy_bad);
        by_id = prc == CURLE_OK;
    }
    if (prc != CURLE_OK) {
        w->last_curl = (int)prc;
        if (!t_stream) g_vdiag.curl_rc = (int)prc;
        win_log("ws fail: %s port=%d curl=%d (%s) proxy=%d", w->host, w->vport, (int)prc,
                curl_easy_strerror(prc), w->via_socks ? 1 : 0);
        return false;
    }
    const char *how = by_path ? " path=endpoint" : by_id ? " path=id" : "";
    if (t_watch) win_log("watch: ws ok %s port=%d%s", w->host, w->vport, how);
    else win_log("voice: ws ok %s port=%d%s", w->host, w->vport, how);
    curl_easy_setopt(w->ws, CURLOPT_TIMEOUT, 0L);
    curl_socket_t sock = CURL_SOCKET_BAD;
    curl_easy_getinfo(w->ws, CURLINFO_ACTIVESOCKET, &sock);
    w->ws_wait = sockwait_new((intptr_t)sock);
    w->ws_dead = false;
    w->ws_close = 0;
    w->in.len = 0;
    w->hb_interval = 0;
    w->hb_acked = true;
    w->next_hb = now_ms() + 15000;
    return true;
}

static void ws_drop(VW *w) {
    if (w->ws_wait) { sockwait_free(w->ws_wait); w->ws_wait = NULL; }
    if (w->ws) { curl_easy_cleanup(w->ws); w->ws = NULL; }
    w->in.len = 0;
    w->next_hb = 0;
}

/* Следующая попытка: паузы 1 -> 2 -> 5 -> 5 ... с, не дольше 30 с от обрыва. */
static void rc_schedule(VW *w) {
    static const int DELAY[] = { 1000, 2000, 5000 };
    i64 now = now_ms();
    if (now - w->rc_start >= 30000) {
        vw_net_error(w, ui_tr("голосовое соединение потеряно и не восстановилось за 30 с"),
                     ui_tr("VLESS: голосовое соединение через туннель не восстановилось за 30 с"));
        return;
    }
    int d = DELAY[w->rc_try < 2 ? w->rc_try : 2];
    w->rc_try++;
    w->rc_at = now + d;
    char m[96];
    snprintf(m, sizeof m, ui_tr("связь потеряна, переподключение через %d с"), d / 1000);
    status_set(VS_CONNECTING, m);
}

/* Обрыв WebSocket: продолжить ту же сессию (RESUME), войти заново через gateway или завершить. */
static void ws_lost(VW *w) {
    int code = w->ws_close;
    bool was_resuming = w->resuming;
    win_log("ws lost code=%d resuming=%d", code, (int)was_resuming);
    ws_drop(w);
    w->ws_dead = false;
    w->resuming = false;
    char e[96];
    switch (code) {
    case 4014: vw_error(w, ui_tr("вас отключили от канала")); return;              /* не переподключаемся */
    case 4021: vw_error(w, ui_tr("голос отключён сервером: слишком много запросов")); return;
    case 4022: vw_error(w, ui_tr("звонок завершён")); return;
    case 4016: case 4017:
        snprintf(e, sizeof e, ui_tr("сквозное шифрование не согласовано (%d)"), code);
        vw_error(w, e);
        return;
    case 0: case 1000: case 1001: case 1005: case 1006: case 4015:
        break;                                   /* сеть или сервер упали: сессию можно продолжить */
    default:
        if (code == 4006 || code == 4009 || (was_resuming && code >= 4000)) {
            /* RESUME не принят (сессия устарела): новый вход через gateway, op 4 — в главном потоке */
            status_set(VS_CONNECTING, ui_tr("сессия голоса устарела: вход заново"));
            atomic_store(&V.last_vclose, code);
            atomic_store(&V.need_rejoin, true);
            atomic_store(&V.stop, true);
            wake_signal(g_wake);
            return;
        }
        snprintf(e, sizeof e, ui_tr("голос закрыт (код %d)"), code);
        vw_error(w, e);
        return;
    }
    if (!w->session_ready) {                     /* сессия не успела начаться: продолжать нечего */
        vw_net_error(w, ui_tr("голосовое соединение потеряно"), ui_tr("VLESS: голосовое соединение через туннель потеряно"));
        return;
    }
    if (!w->rc_start) { w->rc_start = now_ms(); w->rc_try = 0; }
    rc_schedule(w);
}

bool g_audio_busy;
void voice_stats(VoiceStats *out) {
    if (!V.mu) { memset(out, 0, sizeof *out); return; }
    mutex_lock(V.mu);
    *out = V.stats;
    mutex_unlock(V.mu);
}
#ifdef ASTRA_VIDEO
#define VRX vrx                                  /* видео и RTCP камеры — voice_cam.c, звук — on_rtp */
#else
#define VRX on_rtp
#endif
static int voice_thread(void *arg) {
    VW *w = arg;
#ifdef ASTRA_VIDEO
    w->vcodec_ok = true;
#endif
    thread_audio_priority();
    plat_timer_hires(true);                     /* ревью 17: такт 20 мс без дрожи 15,6 мс; вернём при выходе */
    g_audio_busy = true;
    mutex_lock(V.mu);
    memset(&V.stats, 0, sizeof V.stats);
    mutex_unlock(V.mu);
    char err[128] = "";
    w->udp = -1;
    socks_reset(&w->sx);
    char hm[96], ho[96];
    dev_hints(hm, ho);
    int gen = atomic_load(&V.dev_gen);
    w->au = vopen(hm[0] ? hm : NULL, ho[0] ? ho : NULL, err, sizeof err);
    if (!w->au) { status_set(VS_FAILED, err[0] ? err : ui_tr("нет звукового устройства")); }
    int oe;
    w->encd = opus_encoder_create(48000, 2, OPUS_APPLICATION_VOIP, &oe);
    if (oe == OPUS_OK) {
        /* Профиль perf в живом звонке: ~60% процессора — кодировщик SILK, из них половина —
         * квантователь с отложенным решением, который включается со сложности 2. По умолчанию
         * сложность 1 (как в мобильных клиентах), --hq — 8. */
        opus_encoder_ctl(w->encd, OPUS_SET_BITRATE(O.hq ? 64000 : 48000));
        opus_encoder_ctl(w->encd, OPUS_SET_COMPLEXITY(O.hq ? 8 : 1));
        /* Полоса 8 кГц (WB, «HD-голос»): кодировщик работает в чистом SILK без CELT и части
         * пересчётов частоты — по замеру на треть дешевле; для речи разницы на слух нет. */
        if (!O.hq) opus_encoder_ctl(w->encd, OPUS_SET_MAX_BANDWIDTH(OPUS_BANDWIDTH_WIDEBAND));
        opus_encoder_ctl(w->encd, OPUS_SET_INBAND_FEC(1));
        opus_encoder_ctl(w->encd, OPUS_SET_PACKET_LOSS_PERC(10));
        opus_encoder_ctl(w->encd, OPUS_SET_FORCE_CHANNELS(1));
        opus_encoder_ctl(w->encd, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
    } else w->encd = NULL;
    w->enc = EVP_CIPHER_CTX_new();
    w->dec = EVP_CIPHER_CTX_new();

    if (w->demo) {
        status_set(VS_CONNECTED, NULL);
        mutex_lock(V.mu); V.st.dave = false; V.st.ping = 0; mutex_unlock(V.mu);
    } else {
        status_set(VS_CONNECTING, NULL);
        bool proxy_bad;
        if (!ws_connect(w, 10, &proxy_bad)) {
            if (proxy_bad) vw_net_error(w, "", ui_tr("VLESS: голосовой WebSocket нельзя пустить через туннель (curl без прокси?)"));
            else if (!atomic_load(&V.stop)) vw_net_error(w, ui_tr("голосовой сервер недоступен"), ui_tr("VLESS: голосовой сервер недоступен через туннель"));
            goto out;
        }
    }
    w->next_frame = now_ms();
    w->t_audio = now_ms();
    while (!atomic_load(&V.stop)) {
        /* Звук и UDP обслуживаются ровным тактом 20 мс (длина кадра Opus): одно пробуждение на кадр
         * вместо сотен в секунду от устройства и пакетов. Вне такта будят только WebSocket, сокет
         * управления SOCKS5 и команды. */
        Waitable wt[4];
        int n = 0;
        if (w->ws_wait) wt[n++] = sockwait_get(w->ws_wait);
        if (w->sx_wait) wt[n++] = sockwait_get(w->sx_wait);
        if (w->udp_wait && w->session_ready) wt[n++] = sockwait_get(w->udp_wait);   /* ревью 17: пакеты — сразу, не ждут такта */
        wt[n++] = wake_waitable(V.cmd);
        i64 now = now_ms();
        i64 t = w->next_frame;
        if (w->next_hb && w->next_hb < t) t = w->next_hb;
        plat_wait(wt, n, (int)(t > now ? t - now : 0));
        wake_clear(V.cmd);

        if (w->sx_wait) {
            /* TCP управления UDP ASSOCIATE закрылся: туннель для голоса умер, напрямую не идём */
            sockwait_clear(w->sx_wait);
            if (!socks_alive(&w->sx)) { vw_net_error(w, "", ui_tr("VLESS: туннель для голоса оборвался (Xray остановлен?)")); break; }
        }
        if (w->ws_wait) { sockwait_clear(w->ws_wait); vw_read_ws(w); }
        if (w->udp_wait && w->session_ready && w->udp >= 0) {
            sockwait_clear(w->udp_wait);
            unsigned char pk[2048];
            int k;
            for (int g = 0; g < 128 && (k = vudp_recv(w, pk, sizeof pk)) >= 0; g++) if (k > 0) VRX(w, pk, k);
        }
#ifdef ASTRA_VIDEO
        cam_tick(w);                             /* своя камера (кадры, op 12) и видимость камер участников */
#endif
        if (atomic_load(&V.stop)) break;
        if (w->ws_dead) { ws_lost(w); if (atomic_load(&V.stop)) break; }
        now = now_ms();
        if (!w->ws && w->rc_at && now >= w->rc_at) {
            /* переподключение: TLS + Upgrade, затем Hello -> RESUME (op 7) */
            w->rc_at = 0;
            status_set(VS_CONNECTING, ui_tr("переподключение голоса..."));
            bool proxy_bad;
            if (ws_connect(w, 5, &proxy_bad)) { w->resuming = true; w->rc_conn = now_ms(); }
            else if (proxy_bad) { vw_net_error(w, "", ui_tr("VLESS: голосовой WebSocket нельзя пустить через туннель")); break; }
            else if (!atomic_load(&V.stop)) rc_schedule(w);
            if (atomic_load(&V.stop)) break;
            now = now_ms();
        }
        if (w->ws && w->resuming && now - w->rc_conn > 10000) { w->ws_dead = true; w->ws_close = 0; continue; }   /* RESUMED не пришёл */
        if (now < w->next_frame) continue;
        w->next_frame += 20;
        if (w->last_tick) {                      /* гистограмма интервала такта */
            i64 dt = now - w->last_tick;
            w->tick_hist[dt <= 22 ? 0 : dt <= 27 ? 1 : dt <= 32 ? 2 : dt <= 40 ? 3 : dt <= 60 ? 4 : 5]++;
        }
        w->last_tick = now;
        if (now >= w->next_stats) {
            w->next_stats = now + 1000;
            mutex_lock(V.mu);
            memset(&V.stats, 0, sizeof V.stats);
            for (int i = 0; i < w->nsrc && i < 8; i++) { V.stats.src[i] = w->src[i].st; V.stats.src[i].user = w->src[i].user; }
            V.stats.nsrc = w->nsrc < 8 ? w->nsrc : 8;
            V.stats.min_queued_ms = w->min_q;
            {
                long long cpu = plat_thread_cpu_us(), wall = plat_now_us();
                if (w->wall_us0 && wall > w->wall_us0) {
                    V.stats.cap_cpu_pm = (int)((cpu - w->cpu_us0) * 1000 / (wall - w->wall_us0));
                    V.stats.ns_cpu_pm = (int)(w->ns_us * 1000 / (wall - w->wall_us0));
                }
                w->cpu_us0 = cpu; w->wall_us0 = wall; w->ns_us = 0;
                V.stats.ns_mode = w->ns_cur;
                V.stats.ns_mem_kb = w->ns_kb;
            }
            memcpy(V.stats.tick_hist, w->tick_hist, sizeof w->tick_hist);
            mutex_unlock(V.mu);
        }
        if (now >= w->next_gc) {
            /* декодер и буфер — только пока человек говорит: молчащие дольше 30 с освобождаются */
            w->next_gc = now + 1000;
            for (int i = w->nsrc - 1; i >= 0; i--)
                if (now - w->src[i].last_pkt > 30000) { src_free(&w->src[i]); w->src[i] = w->src[--w->nsrc]; }
        }
        if (w->next_frame <= now) w->next_frame = now + 20;      /* проспали — не догоняем */
        if (w->udp >= 0) {
            unsigned char pkt[2048];
            int k;
            for (int g = 0; g < 128 && (k = vudp_recv(w, pkt, sizeof pkt)) >= 0; g++) if (k > 0) VRX(w, pkt, k);
        }
        if (w->au && (audio_lost(w->au) || gen != atomic_load(&V.dev_gen))) {   /* отключили или выбрали другое */
            gen = atomic_load(&V.dev_gen);
            audio_close(w->au);
            dev_hints(hm, ho);
            w->au = vopen(hm[0] ? hm : NULL, ho[0] ? ho : NULL, err, sizeof err);
            w->t_audio = now_ms();
            w->cap_frames = w->out_frames = 0;
            if (!w->au) status_set(VS_FAILED, ui_tr("звуковое устройство отключено"));
        }
        capture_tick(w);
        mix_out(w);
        now = now_ms();
        if (w->ws && w->next_hb && now >= w->next_hb) {
            /* сервер не ответил на прошлый heartbeat: соединение считаем потерянным -> RESUME */
            if (!w->hb_acked && w->hb_interval) { w->ws_dead = true; w->ws_close = 0; continue; }
            vw_heartbeat(w);
            w->next_hb = now + (w->hb_interval ? w->hb_interval : 15000);
        }
        if (w->session_ready && w->udp >= 0 && now >= w->next_ka) {
            /* keepalive UDP раз в 5 с, чтобы NAT не закрыл порт (и во время переподключения WebSocket) */
            unsigned char ka[2] = { 0x13, 0x37 };
            vudp_send(w, ka, 2);
            w->next_ka = now + 5000;
        }
        publish(w);
    }
out:
#ifdef ASTRA_VIDEO
    cam_vw_end(w);                               /* приём камер — до нуля; свою камеру гасит главный поток */
#endif
    plat_timer_hires(false);
    g_audio_busy = false;
    for (int i = 0; i < w->nsrc; i++) src_free(&w->src[i]);
    if (w->denc) daveEncryptorDestroy(w->denc);
    if (w->dave) daveSessionDestroy(w->dave);
    if (w->encd) opus_encoder_destroy(w->encd);
    if (w->enc) EVP_CIPHER_CTX_free(w->enc);
    if (w->dec) EVP_CIPHER_CTX_free(w->dec);
    if (w->ws_wait) sockwait_free(w->ws_wait);
    if (w->udp_wait) sockwait_free(w->udp_wait);
    if (w->sx_wait) sockwait_free(w->sx_wait);
    if (w->ws) curl_easy_cleanup(w->ws);
    udp_close(w->udp);
    socks_close(&w->sx);                         /* закрытие TCP управления снимает сопоставление UDP в Xray */
    if (w->au) audio_close(w->au);
    buf_free(&w->in);
    free(w->mix_acc);
    free(w->mix_out);
    free(w->pcm);
    ns_free(w);                                 /* шумоподавление — только на время звонка */
    if (w->ws_buf) { wipe(w->ws_buf, VW_WSBUF); free(w->ws_buf); }   /* там были кадры голосового gateway */
    json_done();
    wipe(w, sizeof *w);
    free(w);
    mutex_lock(V.mu);
    V.st.nspeaking = 0;
    V.st.mic_live = false;
    V.st.dave = false;
    mutex_unlock(V.mu);
    wake_signal(g_wake);
    return 0;
}

/* ======================= управление из главного потока ======================= */
static void stop_thread(void) {
    if (!V.thr) return;
    atomic_store(&V.stop, true);
    wake_signal(V.cmd);
    thread_join(V.thr);
    V.thr = NULL;
    plat_trim();                                /* декодеры, буферы и сессия DAVE освобождены: вернуть память системе */
    atomic_store(&V.stop, false);
}

static void maybe_start(void) {
    mutex_lock(V.mu);
    bool go = V.st.phase == VS_WAITING && V.have_session && V.have_server;
    mutex_unlock(V.mu);
    if (!go) return;
    /* VLESS: голос (WebSocket и UDP) — только через туннель. Туннель поднимается — ждём (повтор из
     * voice_status); не работает — голос не подключается, напрямую не идём. */
    VlessState vl = vless_state();
    if (vl == VL_STARTING) { status_set(VS_WAITING, ui_tr("ожидание туннеля VLESS")); return; }
    char px[300] = "", sip[64] = "", su[160] = "", sp[160] = "";
    int sport = 0;
    if (vl != VL_OFF) {
        const char *u = vless_proxy_url();
        bool ok = vl == VL_UP && u && strlen(u) < sizeof px &&
                  vless_socks(sip, sizeof sip, &sport, su, sizeof su, sp, sizeof sp);
        if (ok) snprintf(px, sizeof px, "%s", u);
        else {
            wipe(V.token, sizeof V.token);
            wipe(su, sizeof su);
            wipe(sp, sizeof sp);
            status_set(VS_FAILED, ui_tr("VLESS: туннель не работает - голос не подключён"));
            vless_report_failure(ui_tr("голос"));
            atomic_store(&V.need_leave, true);   /* Discord уже ждёт нас в канале: сказать, что вышли */
            return;
        }
    }
    V.via_vless = vl != VL_OFF;
    VW *w = xcalloc(1, sizeof *w);
    w->stopf = &V.stop;
    w->via_socks = V.via_vless;
    memcpy(w->proxy, px, sizeof px);
    memcpy(w->sx_ip, sip, sizeof sip);
    memcpy(w->sx_user, su, sizeof su);
    memcpy(w->sx_pass, sp, sizeof sp);
    w->sx_port = sport;
    wipe(px, sizeof px);
    wipe(su, sizeof su);
    wipe(sp, sizeof sp);
    w->server_id = V.st.guild_id ? V.st.guild_id : V.st.channel_id;
    w->channel_id = V.st.channel_id;
    w->me = S.me_id;
    snprintf(w->session, sizeof w->session, "%s", V.session);
    snprintf(w->token, sizeof w->token, "%s", V.token);
    /* значения от сервера идут в JSON без экранирования: допускаем только безопасные символы */
    bool safe = w->session[0] && w->token[0];
    for (const char *c = w->session; *c && safe; c++) safe = (*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || *c == '.' || *c == '_' || *c == '-';
    for (const char *c = w->token; *c && safe; c++) safe = (*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || *c == '.' || *c == '_' || *c == '-';
    if (!safe || !host_ok(V.endpoint, w->host, sizeof w->host)) {
        wipe(w, sizeof *w);
        free(w);
        wipe(V.token, sizeof V.token);
        status_set(VS_FAILED, safe ? ui_tr("голосовой сервер не из discord.media") : ui_tr("неверные данные голосовой сессии"));
        return;
    }
    {
        const char *pc = strchr(V.endpoint, ':');
        int port = pc ? atoi(pc + 1) : 0;
        w->vport = port > 0 && port < 65536 ? port : 0;
    }
    ep_path(V.endpoint, w->path, sizeof w->path);   /* новые узлы: маршрут в endpoint */
    win_log("voice: ws %s port=%d guild=%llu ch=%llu ep=%s", w->host, w->vport,
            (unsigned long long)V.st.guild_id, (unsigned long long)V.st.channel_id, V.endpoint);
    memset(&g_vdiag, 0, sizeof g_vdiag);
    wipe(V.token, sizeof V.token);
    status_set(VS_CONNECTING, NULL);
    mt_stop_thread();                           /* тест микрофона уступает устройство звонку */
    V.thr = thread_start(voice_thread, w);
    if (!V.thr) { wipe(w, sizeof *w); free(w); status_set(VS_FAILED, ui_tr("не удалось запустить поток")); }   /* в w — токен голоса */
}

int voice_restarts;                             /* selftest: сколько раз вход начинался с полного выхода */
void voice_join(u64 guild_id, u64 channel_id) {
    /* №149 (ревью 13 С1): переход в другой канал — полный выход и обычный вход (~1 с). Переиспользовать
     * голосовое соединение нельзя: группа E2EE (DAVE/MLS) — по каналу, без нового commit/welcome голос
     * ушёл бы под ключом старой группы. Инвариант: без установленного E2EE звук не передаётся. */
    if (V.st.phase != VS_IDLE) { voice_leave(); voice_restarts++; }
    mutex_lock(V.mu);
    memset(&V.st, 0, sizeof V.st);
    V.st.phase = VS_WAITING;
    V.st.guild_id = guild_id;
    V.st.channel_id = channel_id;
    V.have_session = V.have_server = false;
    mutex_unlock(V.mu);
    if (O.demo) {
        VW *w = xcalloc(1, sizeof *w);
        w->demo = true;
        w->me = S.me_id;
        w->channel_id = channel_id;
        mt_stop_thread();                       /* тест микрофона уступает устройство звонку */
        V.thr = thread_start(voice_thread, w);
        store_vs_self(guild_id, channel_id, atomic_load(&V.mute), atomic_load(&V.deaf));   /* демо: вы в списке участников */
        return;
    }
    snprintf(V.gw_sess, sizeof V.gw_sess, "%s", S.session_id ? S.session_id : "");
    gw_voice_state(guild_id, channel_id, atomic_load(&V.mute), atomic_load(&V.deaf));
}

void voice_leave(void) {
#ifdef ASTRA_VIDEO
    cam_on_voice_end();                          /* камера — только в звонке */
#endif
    if (V.st.phase == VS_IDLE) return;
    u64 g = V.st.guild_id;
    if (!O.demo) gw_voice_state(g, 0, false, false);
    else store_vs_self(g, 0, false, false);
    stop_thread();
    mutex_lock(V.mu);
    memset(&V.st, 0, sizeof V.st);
    mutex_unlock(V.mu);
    wipe(V.token, sizeof V.token);
    V.have_session = V.have_server = false;
    V.gw_sess[0] = 0;
    ui_dirty();
}

/* Войти в тот же канал заново через gateway (op 4): новая голосовая сессия и сервер.
 * Не больше двух раз подряд без успешного подключения — дальше понятная ошибка. */
static void voice_rejoin(void) {
    u64 g = V.st.guild_id, c = V.st.channel_id;
    if (!c) return;
    if (++V.rejoins > 2) {
        stop_thread();
        if (!O.demo) gw_voice_state(g, 0, false, false);
        int cc = atomic_load(&V.last_vclose);
        char e[128];
        if (cc) snprintf(e, sizeof e, ui_tr("голос не восстановился (код %d): войдите в канал заново"), cc);
        else snprintf(e, sizeof e, "%s", ui_tr("голос не восстановился: войдите в канал заново"));
        status_set(VS_FAILED, e);
        return;
    }
    voice_join(g, c);
}

/* Паника: остановить голосовой поток без ожидания (процесс сейчас завершится). Для panic.c. */
void voice_panic_stop(void);
void voice_panic_stop(void) {
    atomic_store(&V.mute, true);
    atomic_store(&V.stop, true);
    if (V.cmd) wake_signal(V.cmd);
}

static void resend_state(void) {
    if (V.st.phase == VS_IDLE || O.demo) return;
    gw_voice_state(V.st.guild_id, V.st.channel_id, atomic_load(&V.mute), atomic_load(&V.deaf));
}
static bool snd_ring_playing(void);              /* играет звонок (определение у sound_play): сигнал его не рвёт */
void voice_toggle_mute(void) {
    bool mute = !atomic_load(&V.mute);
    atomic_store(&V.mute, mute);
    if (!snd_ring_playing()) sound_play(mute ? SOUND_MUTE : SOUND_UNMUTE);   /* сигнал: низкий тон — выкл, высокий — вкл; выключенные звуки (F6) уважает sound_play */
    resend_state();
    ui_dirty();
}
void voice_toggle_deaf(void) { atomic_store(&V.deaf, !atomic_load(&V.deaf)); resend_state(); ui_dirty(); }

/* Фоновый тоггл микрофона (таймер окна gui_win.c, 50 мс — работает и когда окно не в фокусе):
 * нажатие клавиши микрофона ловим фронтом — удержание считается один раз. Годится ЛЮБАЯ
 * назначенная клавиша (plat_combo_down): нажатие проходит насквозь, чужие программы его не
 * теряют; Ctrl/Alt-сочетания там же false — их перехватывает RegisterHotKey (gui_win.c).
 * В фокусе окна plat_combo_down отвечает false — обычный ввод уже тогглит, дубли нельзя. */
static bool mic_hk_was;                          /* клавиша была зажата на прошлом опросе */
void voice_mic_poll(void) {
    if (O.demo) return;
    bool down = plat_combo_down(hk_combo(HK_MIC));
    if (down && !mic_hk_was) voice_toggle_mute();
    mic_hk_was = down;
}
/* WM_HOTKEY уже отработал это нажатие (клавиша глобальная): запомнить её состояние, чтобы
 * опрос (50 мс) не тогглил микрофон ВТОРОЙ раз на том же нажатии - иначе на одно нажатие
 * уходило два сигнала, и второй (sound_stop) убивал первый через ~110 мс: из шести гудков
 * слышен был один обрывок. */
void voice_mic_mark(void) { mic_hk_was = plat_combo_down(hk_combo(HK_MIC)); }

void voice_on_state(u64 guild, u64 channel, u64 user, const char *session_id) {
    if (user == S.me_id) win_log("voice state: guild=%llu ch=%llu sess=%d phase=%d", (unsigned long long)guild,
                                 (unsigned long long)channel, session_id && session_id[0] ? 1 : 0, (int)V.st.phase);
    if (user != S.me_id || V.st.phase == VS_IDLE) return;
    if (!channel) {
        /* нас отключили (или мы вышли с другого устройства). Но если мы сами вышли из-за сбоя (VS_FAILED),
         * это подтверждение выхода НЕ должно гасить панель — иначе ошибку не успеть прочитать (issue #2). */
        bool keep_failed = V.st.phase == VS_FAILED;
        stop_thread();
        mutex_lock(V.mu);
        VoicePhase kp = V.st.phase;
        u64 kc = V.st.channel_id, kg = V.st.guild_id;
        char ke[sizeof V.st.error];
        memcpy(ke, V.st.error, sizeof ke);
        memset(&V.st, 0, sizeof V.st);
        if (keep_failed) { V.st.phase = kp; V.st.channel_id = kc; V.st.guild_id = kg; memcpy(V.st.error, ke, sizeof ke); }
        mutex_unlock(V.mu);
        wipe(V.token, sizeof V.token);
        wipe(V.session, sizeof V.session);
        V.have_session = V.have_server = false;
        V.gw_sess[0] = 0;
        if (!keep_failed) ui_notice(ui_tr("вы отключены от голосового канала"));
        return;
    }
    (void)guild;
    mutex_lock(V.mu);
    V.st.channel_id = channel;
    if (session_id) { snprintf(V.session, sizeof V.session, "%s", session_id); V.have_session = true; }
    mutex_unlock(V.mu);
    maybe_start();
}

void voice_on_server(u64 gid, const char *token, const char *endpoint) {
    if (V.st.phase == VS_IDLE) return;
    u64 want = V.st.guild_id ? V.st.guild_id : V.st.channel_id;
    if (gid != want) return;
    if (!endpoint || !token) { status_set(VS_WAITING, NULL); return; }
    bool restart = V.thr != NULL;
    if (restart) stop_thread();
    mutex_lock(V.mu);
    snprintf(V.token, sizeof V.token, "%s", token);
    snprintf(V.endpoint, sizeof V.endpoint, "%s", endpoint);
    V.have_server = true;
    V.st.phase = VS_WAITING;
    mutex_unlock(V.mu);
    maybe_start();
}

/* ---------- №140/146: устройства и тест микрофона ---------- */
void voice_set_device(int out, const char *name) {
    if (!V.mu || out < 0 || out > 1) return;
    mutex_lock(V.mu);
    snprintf(V.dev[out], sizeof V.dev[out], "%s", name ? name : "");
    mutex_unlock(V.mu);
    voice_settings_touch();
    atomic_fetch_add(&V.dev_gen, 1);
    if (V.cmd) wake_signal(V.cmd);
}
const char *voice_device(int out) {
    static char b[96];
    if (!V.mu || out < 0 || out > 1) return "";
    mutex_lock(V.mu);
    snprintf(b, sizeof b, "%s", V.dev[out]);
    mutex_unlock(V.mu);
    return b;
}
static struct { PlatThread *thr; PlatWake *wk; atomic_bool stop; atomic_int level; bool on; } MT;
static int mic_thread(void *arg) {
    (void)arg;
    thread_audio_priority();
    char err[128] = "", hm[96], ho[96];
    dev_hints(hm, ho);
    int gen = atomic_load(&V.dev_gen);
    Audio *au = vopen(hm[0] ? hm : NULL, ho[0] ? ho : NULL, err, sizeof err);
    int16_t mono[FRAME];
    int shown = -1, peak = 0;
    i64 t_show = now_ms();
    while (au && !atomic_load(&MT.stop)) {
        Waitable wt = wake_waitable(MT.wk);
        plat_wait(&wt, 1, 20);                   /* такт 20 мс, как у звонка */
        wake_clear(MT.wk);
        if (audio_lost(au) || gen != atomic_load(&V.dev_gen)) {   /* выбрали другой микрофон — переоткрыть */
            gen = atomic_load(&V.dev_gen);
            audio_close(au);
            dev_hints(hm, ho);
            au = vopen(hm[0] ? hm : NULL, ho[0] ? ho : NULL, err, sizeof err);
            if (!au) break;
        }
        for (int g = 0; g < 8 && audio_read_frame(au, mono); g++) {
            voice_mic_gain_apply(mono, FRAME);   /* проверка показывает уровень с учётом громкости */
            double sum = 0;
            for (int i = 0; i < FRAME; i++) sum += (double)mono[i] * mono[i];
            double rms = sqrt(sum / FRAME) / 32768.0, db = rms > 0 ? 20 * log10(rms) : -100;
            int lv = db <= -60 ? 0 : db >= 0 ? 100 : (int)((db + 60) * 100 / 60);
            if (lv > peak) peak = lv;
        }
        memset(mono, 0, sizeof mono);            /* звук — только в памяти и тут же стирается */
        i64 now = now_ms();
        if (now - t_show >= 100) {               /* не чаще 10 раз в секунду */
            if (peak != shown) { atomic_store(&MT.level, peak); shown = peak; wake_signal(g_wake); }
            peak = 0;
            t_show = now;
        }
    }
    if (au) audio_close(au);
    if (!atomic_load(&MT.stop)) { atomic_store(&MT.level, -1); wake_signal(g_wake); }   /* не открылся / отключили */
    return 0;
}
static void mt_stop_thread(void) {
    if (!MT.thr) return;
    atomic_store(&MT.stop, true);
    wake_signal(MT.wk);
    thread_join(MT.thr);
    MT.thr = NULL;
}
void voice_mic_test(bool on) {
    if (!V.mu) return;
    if (on == MT.on) return;
    MT.on = on;
    if (on) {
        atomic_store(&MT.level, 0);
        if (V.thr) return;                      /* в звонке: уровень — из звонка, устройство второй раз не открываем */
        if (!MT.wk) MT.wk = wake_new();
        atomic_store(&MT.stop, false);
        MT.thr = thread_start(mic_thread, NULL);
        if (!MT.thr) atomic_store(&MT.level, -1);
        return;
    }
    mt_stop_thread();
    if (MT.wk) { wake_free(MT.wk); MT.wk = NULL; }
    atomic_store(&MT.level, -1);
}
int voice_mic_level(void) {
    if (!MT.on) return -1;
    if (V.thr && !MT.thr) return atomic_load(&V.call_level);
    return atomic_load(&MT.level);
}
/* ======================= №69 голосовые сообщения ======================= */
/* Поток: curl (через тот же маршрут, что картинки: VLESS или напрямую) -> разбор Ogg по страницам ->
 * очередь пакетов Opus (<= 64 КБ, при заполнении загрузка ставится на паузу) -> декодер -> кольцо PCM
 * 0,5 с -> вывод. Файл целиком не хранится; по окончании всё стирается и освобождается. */
void net_curl_common(CURL *e);
#define VM_OG_CAP (70u << 10)                   /* страница Ogg <= 65307 байт */
#define VM_PQ_CAP (136u << 10)                  /* ревью 13 М1: 64 КБ впрок + целая страница Ogg (<= 65307) */
#define VM_PQ_HI (64u << 10)
#define VM_RING 24000                           /* 0,5 с моно */
typedef struct {
    u8 *og; size_t ogn;                         /* недоразобранные байты Ogg */
    u8 pk[8192]; size_t pkn; bool pk_bad;       /* собираемый пакет (через страницы) */
    u8 *pq; size_t pqn;                         /* очередь пакетов: [u16 длина][байты] */
    int npk;                                    /* пакетов увидено (0 — OpusHead, 1 — OpusTags) */
    int ch, preskip;
    OpusDecoder *dec;
    int16_t ring[VM_RING]; int rh, rn;          /* кольцо PCM моно */
    int16_t pcm[5760 * 2];                      /* кадр декодера (ревью 13 М2: не static — освобождается) */
    bool bad;                                   /* поток испорчен */
} VmDec;
static void vm_dec_free(VmDec *d) {
    if (d->og) { wipe(d->og, VM_OG_CAP); free(d->og); }
    if (d->pq) { wipe(d->pq, VM_PQ_CAP); free(d->pq); }
    if (d->dec) opus_decoder_destroy(d->dec);
    wipe(d, sizeof *d);
}
static void vm_packet(VmDec *d, const u8 *p, size_t n) {
    if (d->npk == 0) {                          /* OpusHead */
        if (n < 19 || memcmp(p, "OpusHead", 8)) { d->bad = true; return; }
        d->ch = p[9] == 2 ? 2 : 1;
        d->preskip = p[10] | p[11] << 8;
        int e;
        d->dec = opus_decoder_create(48000, d->ch, &e);
        if (e != OPUS_OK) { d->dec = NULL; d->bad = true; }
    } else if (d->npk >= 2) {                   /* звук (1 — OpusTags) */
        if (n > 0xFFFF || d->pqn + 2 + n > VM_PQ_CAP) { d->bad = true; return; }
        d->pq[d->pqn] = (u8)(n & 255); d->pq[d->pqn + 1] = (u8)(n >> 8);
        memcpy(d->pq + d->pqn + 2, p, n);
        d->pqn += 2 + n;
    }
    d->npk++;
}
/* разобрать целые страницы из og */
static void vm_pages(VmDec *d) {
    size_t off = 0;
    while (!d->bad && d->ogn - off >= 27) {
        const u8 *h = d->og + off;
        if (memcmp(h, "OggS", 4) || h[4] != 0) { d->bad = true; break; }
        size_t ns = h[26];
        if (d->ogn - off < 27 + ns) break;
        size_t body = 0;
        for (size_t i = 0; i < ns; i++) body += h[27 + i];
        if (d->ogn - off < 27 + ns + body) break;
        const u8 *b = h + 27 + ns;
        for (size_t i = 0; i < ns && !d->bad; i++) {
            size_t l = h[27 + i];
            if (d->pkn + l > sizeof d->pk) d->pk_bad = true;
            else memcpy(d->pk + d->pkn, b, l);
            d->pkn += l;
            b += l;
            if (l < 255) {                      /* пакет закончен */
                if (!d->pk_bad) vm_packet(d, d->pk, d->pkn);
                else if (d->npk == 0) d->bad = true;   /* OpusHead не влез — поток испорчен */
                else d->npk++;                  /* длинный OpusTags (или слишком большой пакет) — пропустить, счёт не сбивать */
                d->pkn = 0;
                d->pk_bad = false;
            }
        }
        off += 27 + ns + body;
    }
    if (off) { memmove(d->og, d->og + off, d->ogn - off); d->ogn -= off; }
}
static bool vm_feed(VmDec *d, const void *p, size_t n) {   /* false — испорчено */
    if (!d->og) { d->og = xmalloc(VM_OG_CAP); d->pq = xmalloc(VM_PQ_CAP); }
    while (n && !d->bad) {
        size_t k = VM_OG_CAP - d->ogn < n ? VM_OG_CAP - d->ogn : n;
        if (!k) { d->bad = true; break; }
        memcpy(d->og + d->ogn, p, k);
        d->ogn += k;
        p = (const u8 *)p + k;
        n -= k;
        vm_pages(d);
    }
    return !d->bad;
}
/* декодировать пакеты, пока в кольце есть место на самый длинный кадр (120 мс) */
static void vm_decode(VmDec *d) {
    int16_t *pcm = d->pcm;
    while (d->dec && d->pqn >= 2 && VM_RING - d->rn >= 5760) {
        size_t n = (size_t)d->pq[0] | (size_t)d->pq[1] << 8;
        int got = opus_decode(d->dec, d->pq + 2, (opus_int32)n, pcm, 5760, 0);
        memmove(d->pq, d->pq + 2 + n, d->pqn - 2 - n);
        d->pqn -= 2 + n;
        if (got < 0) continue;                  /* битый пакет — пропустить */
        for (int i = 0; i < got; i++) {
            int16_t s = d->ch == 2 ? (int16_t)(((int)pcm[i * 2] + pcm[i * 2 + 1]) / 2) : pcm[i];
            if (d->preskip > 0) { d->preskip--; continue; }
            d->ring[(d->rh + d->rn) % VM_RING] = s;
            d->rn++;
        }
    }
}

static struct {
    PlatMutex *mu;
    PlatThread *thr;
    PlatWake *wk;
    atomic_bool stop, done;
    atomic_int pos_ms;
    char url[1100], proxy[300], out[96];
    VoiceMsgState st;                           /* под mu */
    i64 demo_t0;                                /* демо: воспроизведение по часам, без звука */
} VM;
static void vm_err(const char *e) {
    mutex_lock(VM.mu);
    snprintf(VM.st.err, sizeof VM.st.err, "%s", e);
    mutex_unlock(VM.mu);
}
typedef struct { VmDec d; CURL *e; bool paused; } VmCtx;
static size_t vm_write(char *p, size_t sz, size_t nm, void *u) {
    VmCtx *c = u;
    if (atomic_load(&VM.stop)) return 0;
    if (c->d.pqn + c->d.ogn > VM_PQ_HI) { c->paused = true; return CURL_WRITEFUNC_PAUSE; }   /* хватит впрок — пауза */
    return vm_feed(&c->d, p, sz * nm) ? sz * nm : 0;
}
static int vm_thread(void *arg) {
    (void)arg;
    thread_audio_priority();
    VmCtx *c = xcalloc(1, sizeof *c);
    char err[128] = "";
    Audio *au = g_audio_fake ? NULL : audio_open_out(VM.out[0] ? VM.out : NULL, err, sizeof err);
    CURLM *m = NULL;
    if (!au) { vm_err(g_audio_fake ? ui_tr("звук выключен (selftest)") : err[0] ? err : ui_tr("нет устройства вывода")); goto out; }
    c->e = curl_easy_init();
    m = curl_multi_init();
    if (!c->e || !m) { vm_err(ui_tr("не удалось начать загрузку")); goto out; }
    net_curl_common(c->e);
    curl_easy_setopt(c->e, CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(c->e, CURLOPT_PROXY, VM.proxy);
    curl_easy_setopt(c->e, CURLOPT_NOPROXY, "");
    if (VM.proxy[0]) curl_easy_setopt(c->e, CURLOPT_SOCKS5_AUTH, (long)CURLAUTH_BASIC);
    curl_easy_setopt(c->e, CURLOPT_URL, VM.url);
    curl_easy_setopt(c->e, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(c->e, CURLOPT_MAXFILESIZE_LARGE, (curl_off_t)(25 << 20));
    curl_easy_setopt(c->e, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(c->e, CURLOPT_WRITEFUNCTION, vm_write);
    curl_easy_setopt(c->e, CURLOPT_WRITEDATA, c);
    curl_multi_add_handle(m, c->e);
    bool eof = false, started = false;
    long played = 0;                            /* сэмплов отдано на вывод */
    i64 last_pub = 0, idle_since = 0;
    int16_t st2[960 * 2];
    while (!atomic_load(&VM.stop)) {
        int running = 0;
        curl_multi_perform(m, &running);
        CURLMsg *msg;
        int q;
        while ((msg = curl_multi_info_read(m, &q))) {
            if (msg->msg != CURLMSG_DONE) continue;
            long status = 0;
            curl_easy_getinfo(c->e, CURLINFO_RESPONSE_CODE, &status);
            if (msg->data.result != CURLE_OK || status != 200) {
                char b[120];
                snprintf(b, sizeof b, status ? ui_tr("голосовое не загрузилось: HTTP %ld") : ui_tr("голосовое не загрузилось: нет связи"), status);
                vm_err(b);
                atomic_store(&VM.stop, true);
            }
            eof = true;
        }
        if (c->d.bad) { vm_err(ui_tr("голосовое сообщение повреждено")); break; }
        vm_decode(&c->d);
        if (c->paused && c->d.pqn + c->d.ogn < VM_PQ_HI / 2) { c->paused = false; curl_easy_pause(c->e, CURLPAUSE_CONT); }
        if (!started && (c->d.rn >= 4800 || (eof && c->d.rn))) started = true;   /* 100 мс впрок — начинаем */
        if (started) {
            int space = audio_render_space(au);
            while (space >= 960 && c->d.rn > 0) {
                int k = c->d.rn < 960 ? c->d.rn : 960;
                for (int i = 0; i < k; i++) { int16_t s = c->d.ring[(c->d.rh + i) % VM_RING]; st2[i * 2] = st2[i * 2 + 1] = s; }
                audio_render_write(au, st2, k);
                c->d.rh = (c->d.rh + k) % VM_RING;
                c->d.rn -= k;
                played += k;
                space -= k;
            }
        }
        i64 now = now_ms();
        if (now - last_pub >= 250) { atomic_store(&VM.pos_ms, (int)(played / 48)); last_pub = now; wake_signal(g_wake); }
        if (eof && !c->d.rn && !c->d.pqn) {     /* всё отдано: дать устройству доиграть ~120 мс */
            if (!idle_since) idle_since = now;
            if (now - idle_since > 150) break;
        }
        if (audio_lost(au)) { vm_err(ui_tr("устройство вывода отключено")); break; }
        if (curl_multi_poll(m, NULL, 0, 20, NULL) != CURLM_OK) plat_wait(NULL, 0, 20);
    }
    atomic_store(&VM.pos_ms, (int)(played / 48));
out:
    if (m && c->e) curl_multi_remove_handle(m, c->e);
    if (c->e) curl_easy_cleanup(c->e);
    if (m) curl_multi_cleanup(m);
    if (au) audio_close(au);
    vm_dec_free(&c->d);
    free(c);
    atomic_store(&VM.done, true);
    wake_signal(g_wake);
    return 0;
}
static void vm_join(void) {
    if (!VM.thr) return;
    atomic_store(&VM.stop, true);
    thread_join(VM.thr);
    VM.thr = NULL;
    wipe(VM.url, sizeof VM.url);
    wipe(VM.proxy, sizeof VM.proxy);
}
void vmsg_stop(void) {
    vm_join();
    if (!VM.mu) return;
    mutex_lock(VM.mu);
    VM.st.active = VM.st.loading = false;
    mutex_unlock(VM.mu);
    VM.demo_t0 = 0;
    ui_dirty();
}
bool vmsg_play(u64 mid) {
    if (!VM.mu) VM.mu = mutex_new();
    vmsg_stop();
    Message *m = msg_find(mid, NULL);
    mutex_lock(VM.mu);
    memset(&VM.st, 0, sizeof VM.st);
    VM.st.mid = mid;
    mutex_unlock(VM.mu);
    if (!m || !m->voice_secs) { vm_err(ui_tr("это не голосовое сообщение")); return false; }
    /* ссылка — из строки вложения (маркер ATT_MARK), только CDN Discord; просроченная — обновлённая */
    const char *c = m->content ? strchr(m->content, ATT_MARK) : NULL;
    const char *u = c ? strstr(c, "] https://") : NULL;
    char url[1100] = "";
    if (u) { u += 2; size_t k = 0; while (u[k] && u[k] != '\n' && u[k] != ' ' && k + 1 < sizeof url) { url[k] = u[k]; k++; } url[k] = 0; }
    if (!url[0] || !cdn_host_ok(url)) { vm_err(ui_tr("нет ссылки на голосовое")); return false; }
    if (cdn_expired(url)) {
        const char *f = cdn_fresh(url);
        if (!f) { cdn_want(url); vm_err(ui_tr("ссылка устарела — обновляется, нажмите ещё раз через пару секунд")); return false; }
        snprintf(url, sizeof url, "%s", f);
    }
    mutex_lock(VM.mu);
    VM.st.active = VM.st.loading = true;
    VM.st.dur_ms = m->voice_secs * 1000;
    mutex_unlock(VM.mu);
    atomic_store(&VM.pos_ms, 0);
    if (O.demo) { VM.demo_t0 = now_ms(); ui_dirty(); return true; }   /* демо: по часам, без сети и звука */
    VlessState vs = vless_state();
    const char *px = vs == VL_OFF ? "" : vless_proxy_url();
    if (!px) { vm_err(ui_tr("VLESS ещё не готов")); vmsg_stop(); return false; }
    snprintf(VM.url, sizeof VM.url, "%s", url);
    snprintf(VM.proxy, sizeof VM.proxy, "%s", px);
    { char hm[96]; dev_hints(hm, VM.out); }
    atomic_store(&VM.stop, false);
    atomic_store(&VM.done, false);
    VM.thr = thread_start(vm_thread, NULL);
    if (!VM.thr) { vm_err(ui_tr("не удалось запустить воспроизведение")); vmsg_stop(); return false; }
    ui_dirty();
    return true;
}
const VoiceMsgState *vmsg_state(void) {
    static VoiceMsgState out;
    if (!VM.mu) { memset(&out, 0, sizeof out); return &out; }
    if (VM.thr && atomic_load(&VM.done)) {      /* поток закончил — забрать и освободить */
        vm_join();
        mutex_lock(VM.mu);
        VM.st.active = VM.st.loading = false;
        mutex_unlock(VM.mu);
    }
    mutex_lock(VM.mu);
    out = VM.st;
    mutex_unlock(VM.mu);
    if (VM.demo_t0) {
        out.pos_ms = (int)(now_ms() - VM.demo_t0);
        out.loading = false;
        if (out.pos_ms >= out.dur_ms) { out.pos_ms = out.dur_ms; out.active = false; VM.demo_t0 = 0; mutex_lock(VM.mu); VM.st.active = VM.st.loading = false; mutex_unlock(VM.mu); }
    } else {
        out.pos_ms = atomic_load(&VM.pos_ms);
        if (out.pos_ms > 0 || !out.active) out.loading = false;   /* закончилось/остановлено — не «загрузка» */
    }
    return &out;
}
/* selftest: разбор Ogg/Opus без сети и звука — свой поток Ogg из закодированного тона */
static void vm_put_page(Buf *b, const u8 *segs, int ns, const u8 *body, size_t bl, u8 type) {
    u8 h[27] = { 'O', 'g', 'g', 'S', 0, type };
    h[26] = (u8)ns;
    buf_put(b, (const char *)h, 27);
    buf_put(b, (const char *)segs, (size_t)ns);
    buf_put(b, (const char *)body, bl);
}
static bool vm_selftest(long *samples, double *rms) {
    int e;
    OpusEncoder *enc = opus_encoder_create(48000, 1, OPUS_APPLICATION_VOIP, &e);
    if (e != OPUS_OK) return false;
    Buf ogg = {0};
    u8 head[19] = { 'O', 'p', 'u', 's', 'H', 'e', 'a', 'd', 1, 1, 0x38, 0x01, 0x80, 0xBB, 0, 0, 0, 0, 0 };   /* 1 канал, preskip 312 */
    u8 s1 = 19;
    vm_put_page(&ogg, &s1, 1, head, 19, 2);
    {   /* OpusTags на 10 000 байт (больше буфера пакета): не должен «съесть» первый звуковой пакет */
        enum { TAGS_N = 10000 };                 /* в куче: static держал бы 10 КБ частной памяти всегда */
        u8 *tags = xcalloc(TAGS_N, 1);
        memcpy(tags, "OpusTags", 8);
        u8 segs[40];
        int ns = 0;
        size_t left = TAGS_N;
        while (left >= 255) { segs[ns++] = 255; left -= 255; }
        segs[ns++] = (u8)left;
        vm_put_page(&ogg, segs, ns, tags, TAGS_N, 0);
        free(tags);
    }
    /* 50 кадров по 20 мс в страницах по 10 пакетов */
    for (int pg = 0; pg < 5; pg++) {
        u8 segs[255], body[10 * 1275];
        int ns = 0;
        size_t bl = 0;
        for (int f = 0; f < 10; f++) {
            int16_t pcm[960];
            for (int i = 0; i < 960; i++) pcm[i] = (int16_t)(8000 * sin(2 * 3.14159265 * 440 * ((pg * 10 + f) * 960 + i) / 48000.0));
            int n = opus_encode(enc, pcm, 960, body + bl, 1275);
            if (n < 0) { opus_encoder_destroy(enc); buf_free(&ogg); return false; }
            int left = n;
            while (left >= 255) { segs[ns++] = 255; left -= 255; }
            segs[ns++] = (u8)left;
            bl += (size_t)n;
        }
        vm_put_page(&ogg, segs, ns, body, bl, 0);
    }
    opus_encoder_destroy(enc);
    VmDec *d = xcalloc(1, sizeof *d);
    bool ok = true;
    for (size_t i = 0; i < ogg.len && ok; i += 777) ok = vm_feed(d, ogg.p + i, ogg.len - i < 777 ? ogg.len - i : 777);   /* кусками, как из сети */
    long got = 0;
    double sum = 0;
    while (ok && (d->pqn || d->rn)) {
        vm_decode(d);
        for (; d->rn; d->rn--, d->rh = (d->rh + 1) % VM_RING) { double s = d->ring[d->rh]; sum += s * s; got++; }
    }
    *samples = got;
    *rms = got ? sqrt(sum / (double)got) : 0;
    vm_dec_free(d);
    free(d);
    buf_free(&ogg);
    return ok;
}
/* ---------- №145 звуки звонка (синтез) ---------- */
/* тон частоты f, длительность ms, громкость a (0..1) с мягкими краями 5 мс; t — сдвиг записи */
static int snd_tone(int16_t *o, int max, int at, double f, int ms, double a) {
    int n = 48 * ms;
    for (int i = 0; i < n && at + i < max; i++) {
        double env = 1.0;
        if (i < 240) env = i / 240.0;
        if (n - i < 240) env = (n - i) / 240.0;
        o[at + i] = (int16_t)(sin(2 * 3.14159265358979 * f * i / 48000.0) * a * env * 32767);
    }
    return at + n < max ? at + n : max;
}
static int snd_gap(int16_t *o, int max, int at, int ms) {
    int n = 48 * ms;
    for (int i = 0; i < n && at + i < max; i++) o[at + i] = 0;
    return at + n < max ? at + n : max;
}
int sound_synth(int which, int16_t *o, int max) {
    int k = 0;
    switch (which) {
    case SOUND_RING: k = snd_tone(o, max, k, 440, 350, 0.25); k = snd_tone(o, max, k, 554, 350, 0.25); k = snd_gap(o, max, k, 1300); break;
    case SOUND_JOIN: k = snd_tone(o, max, k, 523, 90, 0.2); k = snd_tone(o, max, k, 784, 120, 0.2); break;
    case SOUND_LEAVE: k = snd_tone(o, max, k, 784, 90, 0.2); k = snd_tone(o, max, k, 523, 120, 0.2); break;
    case SOUND_MUTE: k = snd_tone(o, max, k, 330, 100, 0.55); break;
    case SOUND_UNMUTE: k = snd_tone(o, max, k, 660, 100, 0.55); break;
    case SOUND_MSG: k = snd_tone(o, max, k, 880, 150, 0.35); k = snd_gap(o, max, k, 40); k = snd_tone(o, max, k, 1175, 220, 0.35); break;
    default: break;
    }
    return k;
}
static struct { PlatThread *thr; PlatWake *wk; atomic_bool stop; int which; bool off; } SN;

static int snd_thread(void *arg) {
    (void)arg;
    thread_audio_priority();
    char err[128] = "", hm[96], ho[96];
    dev_hints(hm, ho);
    Audio *au = (g_audio_fake || O.demo) ? NULL /* в --demo и --shot звуки не открывают вывод */ : audio_open_out(ho[0] ? ho : NULL, err, sizeof err);
    int16_t *pcm = xmalloc(48000 * 3 * sizeof(int16_t)), st[960 * 2];
    int n = sound_synth(SN.which, pcm, 48000 * 3), pos = 0, loops = 0;
    while (au && !atomic_load(&SN.stop)) {
        int space = audio_render_space(au);
        while (space >= 960 && pos < n) {
            int k = n - pos < 960 ? n - pos : 960;
            for (int i = 0; i < k; i++) st[i * 2] = st[i * 2 + 1] = pcm[pos + i];
            audio_render_write(au, st, k);
            pos += k;
            space -= k;
        }
        if (pos >= n) {
            if (SN.which == SOUND_RING && ++loops < 15) pos = 0;   /* звонок — до 15 повторов (~30 с) или sound_stop */
            else {
                /* дать доиграть: ждать, пока движок вытянет буфер в ноль (раньше ждали 150 мс —
                 * закрытие устройства резало хвост сигнала 250-410 мс). Каждый виток гасим сигнал
                 * wake: sound_stop будит уже умерший поток, сигнал остаётся висеть, все waits
                 * возвращаются мгновенно и устройство закрывалось с ПОЛНЫМ буфером - сигнал не
                 * звучал вовсе (все звуки после первого молчали). Останов (спам гудками) буфер
                 * не режет: после сигнала останова даём дозвучать ещё до ~80 мс, гудок 100 мс
                 * успевает целиком, следующий стартует максимум на эти же ~80 мс позже */
                int pad = 0, guard = 0, sg = 0;
                Waitable wt = wake_waitable(SN.wk);
                while ((pad = audio_render_padding(au)) > 0 && guard++ < 180) {
                    wake_clear(SN.wk);                             /* сигнал не должен превращать poll в мгновенный */
                    if (atomic_load(&SN.stop) && ++sg > 16) break; /* после останова: дозвучать до ~80 мс */
                    plat_wait(&wt, 1, 5);
                }
                break;
            }
        }
        Waitable wt = wake_waitable(SN.wk);
        plat_wait(&wt, 1, 20);
        wake_clear(SN.wk);
    }
    if (au && pos < n && atomic_load(&SN.stop) && SN.which != SOUND_RING) {
        /* прервали короткий сигнал на середине (следующий гудок, выключение звука): дописываем
         * спад ~8 мс вместо щелчка обрыва и даём буферу дозвучать (до ~80 мс) - без этого хвост
         * гудка пропадал. Звонок не ждём: его буфер велик, обрыв маскируется следующим сигналом */
        int tail = n - pos < 384 ? n - pos : 384;
        for (int i = 0; i < tail; i++) {
            int16_t v = (int16_t)((double)pcm[pos + i] * (1.0 - (double)i / (double)tail));
            st[i * 2] = st[i * 2 + 1] = v;
        }
        if (audio_render_space(au) >= tail) audio_render_write(au, st, tail);
        pos += tail;
        int pad = 0, guard = 0;
        Waitable wt = wake_waitable(SN.wk);
        while ((pad = audio_render_padding(au)) > 0 && guard++ < 16) {
            wake_clear(SN.wk);
            plat_wait(&wt, 1, 5);
        }
    }
    if (au) audio_close(au);
    free(pcm);
    return 0;
}
void sound_stop(void) {
    if (!SN.thr) return;
    atomic_store(&SN.stop, true);
    if (SN.wk) wake_signal(SN.wk);
    thread_join(SN.thr);
    SN.thr = NULL;
}
void sound_play(int which) {
    if (SN.off || which < SOUND_RING || which > SOUND_MSG) return;
    sound_stop();
    if (!SN.wk) SN.wk = wake_new();
    SN.which = which;
    atomic_store(&SN.stop, false);
    SN.thr = thread_start(snd_thread, NULL);
}
void sounds_enable(bool on) { SN.off = !on; if (!on) sound_stop(); voice_settings_touch(); }
bool sounds_enabled(void) { return !SN.off; }

static bool snd_ring_playing(void) { return SN.thr && SN.which == SOUND_RING; }

/* Короткий сигнал уведомления (pref.c: prefs()->sound) с диагностикой: NULL - сигнал запущен,
 * иначе строка-причина молчания. out/outn - куда пойдёт звук: выбранное устройство или по
 * умолчанию (может быть NULL). Устройство ЗДЕСЬ не открываем: синхронное открытие в интерфейсе
 * могло заморозить окно навсегда (внутренний ретрай AUDIOSES). Сигнал играет в snd_thread тем
 * же путём, что всегда; итог открытия видно в настройках (audio_out_last) и в самотесте. */
const char *sound_msg_diag(char *out, size_t outn) {
    static char why[160];                        /* причина молчания: читается сразу после вызова (однопоточно) */
    char hm[96], ho[96];
    dev_hints(hm, ho);
    if (out && outn) snprintf(out, outn, "%s", ho[0] ? ho : ui_tr("по умолчанию (для связи)"));
    if (!prefs()->sound) { snprintf(why, sizeof why, "%s", ui_tr("звук уведомлений выключен: галочка «Короткий сигнал при уведомлении» (Настройки - УВЕДОМЛЕНИЯ: ЗВУК)")); return why; }
    if (SN.off) { snprintf(why, sizeof why, "%s", ui_tr("звуки выключены: галочка «Звуки звонка и событий» (Голос и видео - ЗВУКИ И ФИЛЬТР)")); return why; }
    if (snd_ring_playing()) { snprintf(why, sizeof why, "%s", ui_tr("сейчас играет звонок: сигнал прозвучит после него")); return why; }
    sound_play(SOUND_MSG);
    return NULL;
}

/* ======================= сохранение настроек голоса ======================= */
/* Запись "voice" в системном хранилище (как токен: Диспетчер учётных данных / Secret Service / Keychain), без
 * файлов. Текст «ключ=значение» построчно: громкость микрофона, выбранные микрофон и вывод, порог активации,
 * авто, шумоподавление, фильтр гула, приглушение, звуки, клавиша рации, громкость собеседников (только не 100 %)
 * и громкость звука трансляций (sv, отдельный ключ — демка не трогает голос участника).
 * Изменения пишутся через 1,5 с после последнего (не на каждый щелчок) и при выходе; та же строка — не пишется.
 * --no-save — только чтение; --demo и самопроверка — хранилище не трогают. Стирается паникой и --logout. */
#define VS_CAP 2500                             /* Windows: запись не больше 2560 байт */
#define VS_HEAD "astra-voice 1\n"
static bool vs_on;                              /* настройки загружены: дальше изменения сохраняются */
/* «Скрывать окно от снимков экрана и трансляций» (Video, Windows и macOS): по умолчанию выкл. — «Ножницы»,
 * снимки и чужая демонстрация экрана видят окно (issue #10). Хранится в той же записи настроек. */
static atomic_bool g_hide_cap;
void app_hide_capture_set(bool on) { atomic_store(&g_hide_cap, on); voice_settings_touch(); }
bool app_hide_capture(void) { return atomic_load(&g_hide_cap); }
static char vs_last[VS_CAP];
static i64 vs_due;
static void voice_settings_touch(void) { if (vs_on) vs_due = now_ms() + 1500; }
static bool vs_name_ok(const char *s) {
    size_t n = strlen(s);
    if (n >= 96) return false;
    for (size_t i = 0; i < n; i++) if ((unsigned char)s[i] < 0x20 || s[i] == 0x7f) return false;
    return true;
}
int voice_settings_format(char *b, size_t cap) {
    char dev[2][96];
    for (int o = 0; o < 2; o++) snprintf(dev[o], sizeof dev[o], "%s", V.mu ? voice_device(o) : "");
    int k = snprintf(b, cap, VS_HEAD "gain=%d\nvad=%d\nvadauto=%d\nns=%d\nhpf=%d\nduck=%d\nsounds=%d\nptt=%d\nhidecap=%d\n",
                     voice_mic_gain(), atomic_load(&V.vad_db), atomic_load(&V.vad_auto) ? 1 : 0, voice_ns_mode(),
                     voice_hpf_on() ? 1 : 0, voice_duck_others_on() ? 1 : 0, sounds_enabled() ? 1 : 0, atomic_load(&V.ptt_vk),
                     app_hide_capture() ? 1 : 0);
    if (k < 0 || (size_t)k >= cap) return -1;
    for (int o = 0; o < 2; o++) {
        if (!dev[o][0] || !vs_name_ok(dev[o])) continue;
        int m = snprintf(b + k, cap - (size_t)k, "%s=%s\n", o ? "out" : "mic", dev[o]);
        if (m < 0 || (size_t)m >= cap - (size_t)k) return k;
        k += m;
    }
    if (V.mu) mutex_lock(V.mu);
    for (int i = 0; i < V.nvols; i++) {
        int pct = (int)(V.vols[i].vol * 100 + 0.5f);
        if (pct == 100) continue;
        int m = snprintf(b + k, cap - (size_t)k, "v=%llu:%d\n", (unsigned long long)V.vols[i].user, pct);
        if (m < 0 || (size_t)m >= cap - (size_t)k) break;   /* не влезло — остальные не сохраняются */
        k += m;
    }
    for (int i = 0; i < V.nsvol; i++) {                   /* звук трансляций: свой ключ, свой ряд */
        int pct = (int)(V.svol[i].vol * 100 + 0.5f);
        if (pct == 100) continue;
        int m = snprintf(b + k, cap - (size_t)k, "sv=%llu:%d\n", (unsigned long long)V.svol[i].user, pct);
        if (m < 0 || (size_t)m >= cap - (size_t)k) break;
        k += m;
    }
    if (V.mu) mutex_unlock(V.mu);
    return k;
}
/* Разбор: чужие и испорченные строки пропускаются, значения — только из допустимых пределов. */
bool voice_settings_parse(const char *s) {
    if (strncmp(s, VS_HEAD, strlen(VS_HEAD))) return false;
    s += strlen(VS_HEAD);
    while (*s) {
        const char *e = strchr(s, '\n');
        size_t n = e ? (size_t)(e - s) : strlen(s);
        char ln[128];
        if (n < sizeof ln) {
            memcpy(ln, s, n);
            ln[n] = 0;
            char *eq = strchr(ln, '=');
            if (eq) {
                *eq = 0;
                const char *key = ln, *val = eq + 1;
                char *end = NULL;
                long x = strtol(val, &end, 10);
                bool num = end && end != val && !*end;
                if (!strcmp(key, "gain") && num && x >= 0 && x <= 400) voice_mic_gain_set((int)x);
                else if (!strcmp(key, "vad") && num && x >= -70 && x <= -10) atomic_store(&V.vad_db, (int)x);
                else if (!strcmp(key, "vadauto") && num && (x == 0 || x == 1)) voice_vad_auto(x == 1);
                else if (!strcmp(key, "ns") && num && x >= NS_OFF && x <= NS_RNNOISE) voice_ns_set((int)x);
                else if (!strcmp(key, "hpf") && num && (x == 0 || x == 1)) voice_hpf(x == 1);
                else if (!strcmp(key, "duck") && num && (x == 0 || x == 1)) voice_duck_others(x == 1);
                else if (!strcmp(key, "sounds") && num && (x == 0 || x == 1)) sounds_enable(x == 1);
                else if (!strcmp(key, "ptt") && num && x >= 0 && x < 256) voice_ptt_bind((int)x);
                else if (!strcmp(key, "hidecap") && num && (x == 0 || x == 1)) app_hide_capture_set(x == 1);
                else if ((!strcmp(key, "mic") || !strcmp(key, "out")) && *val && vs_name_ok(val) && V.mu) {
                    int o = key[0] == 'o';
                    if (!(o ? O.out : O.mic)) {      /* --mic= / --out= в командной строке важнее сохранённого */
                        mutex_lock(V.mu);
                        snprintf(V.dev[o], sizeof V.dev[o], "%s", val);
                        mutex_unlock(V.mu);
                    }
                } else if ((!strcmp(key, "v") || !strcmp(key, "sv")) && V.mu) {
                    Vol *tab = key[1] ? V.svol : V.vols;   /* "sv" — звук трансляций, "v" — голос участника */
                    int *nt = key[1] ? &V.nsvol : &V.nvols;
                    char *c = NULL;
                    unsigned long long id = strtoull(val, &c, 10);
                    long pct = c && *c == ':' ? strtol(c + 1, &end, 10) : -1;
                    if (id && c && *c == ':' && end && !*end && pct >= 0 && pct <= 200) {
                        mutex_lock(V.mu);
                        int i;
                        for (i = 0; i < *nt && tab[i].user != id; i++) {}
                        if (i == *nt && *nt < 64) (*nt)++;
                        if (i < 64) tab[i] = (Vol){ id, pct / 100.0f };
                        mutex_unlock(V.mu);
                    }
                }
            }
        }
        if (!e) break;
        s = e + 1;
    }
    return true;
}
void voice_settings_load(void) {
    if (O.demo) return;
    char *b = xmalloc(VS_CAP + 1);
    int n = keyring_load("voice", b, VS_CAP + 1);
    if (n > 0) { b[n] = 0; voice_settings_parse(b); }
    free(b);
    if (voice_settings_format(vs_last, sizeof vs_last) < 0) vs_last[0] = 0;
    vs_on = !O.no_save;
}
void voice_settings_flush(void) {
    vs_due = 0;
    if (!vs_on) return;
    char *b = xmalloc(VS_CAP);
    int n = voice_settings_format(b, VS_CAP);
    if (n > 0 && strcmp(b, vs_last) && keyring_save("voice", b, (size_t)n)) memcpy(vs_last, b, (size_t)n + 1);
    free(b);
}
static void voice_settings_tick(void) { if (vs_due && now_ms() >= vs_due) voice_settings_flush(); }
void voice_settings_forget(void) {               /* паника, --logout: перестать писать и стереть запись */
    vs_on = false;
    vs_due = 0;
    keyring_delete("voice");
}

void voice_shutdown(void) {
    sound_stop();
    if (SN.wk) { wake_free(SN.wk); SN.wk = NULL; }
    voice_mic_test(false);
    vmsg_stop();
    voice_leave();
    stop_thread();
}

/* ======================= самопроверка голосового тракта (без сети) ======================= */
int panic_selftest(void (*check)(bool ok, const char *what));   /* panic.c */

/* Тон 440 Гц через смену голоса: основная частота по пересечениям нуля, отношение уровней (RMS),
 * отсутствие скачков сильнее, чем позволяет крутизна синуса. Первые 200 мс — переход, не считаются. */
static void fx_measure(VoiceFx m, double *freq, double *level, bool *jumps_ok) {
    voicefx_set(m);
    int16_t fr[FRAME];
    static double ph;                            /* тон непрерывен между вызовами: скачок входа не в счёт */
    static int last;
    double ein = 0, eout = 0;
    long cross = 0;
    int sign = 0;
    const double A = 30000;
    for (int f = 0; f < 110; f++) {
        for (int i = 0; i < FRAME; i++) {
            fr[i] = (int16_t)(A * sin(ph));
            ph += 2 * 3.14159265358979 * 440 / 48000;
            if (f >= 10) ein += (double)fr[i] * fr[i];
        }
        voicefx_process(fr, FRAME);
        for (int i = 0; i < FRAME; i++) {
            int y = fr[i];
            /* крутизна синуса 550 Гц амплитуды A — 0,072*A на отсчёт; вдвое больше — щелчок */
            if (abs(y - last) > (int)(0.15 * A)) *jumps_ok = false;
            last = y;
            if (f < 10) continue;
            eout += (double)y * y;
            int s = y > 200 ? 1 : y < -200 ? -1 : 0;           /* с гистерезисом: шум у нуля не считается */
            if (s && s != sign) { if (sign) cross++; sign = s; }
        }
    }
    *freq = cross / 2.0 / (100 * 0.020);
    *level = ein > 0 ? sqrt(eout / ein) : 0;
}
/* Ревью треска: непрерывность пути приёма. Синус 440 Гц -> Opus (с FEC) -> пакеты с джиттером 0..60 мс,
 * потерей 3 % и перестановками -> src_rx -> кольцо -> src_pull по такту 14..34 мс -> «устройство», которое
 * играет 48 кГц по своим часам. Считаем: обрывы (скачок > 2500 между соседними сэмплами), паузы (>= 5 мс почти
 * нуля посреди речи), опустошения устройства. */
static u32 ct_rng = 12345;
static u32 ct_rand(void) { ct_rng = ct_rng * 1103515245u + 12345u; return ct_rng >> 8; }
static void cont_test(int *jumps, int *gaps, int *dev_empty, long *played) {
    int e;
    OpusEncoder *enc = opus_encoder_create(48000, 2, OPUS_APPLICATION_VOIP, &e);
    opus_encoder_ctl(enc, OPUS_SET_INBAND_FEC(1));
    opus_encoder_ctl(enc, OPUS_SET_PACKET_LOSS_PERC(5));
    enum { NPK = 200 };                         /* 4 с */
    unsigned char (*pk)[400] = xcalloc(NPK, sizeof *pk);   /* в куче: только на время проверки */
    int *pkn = xcalloc(NPK, sizeof *pkn), *at = xcalloc(NPK, sizeof *at), *order = xcalloc(NPK, sizeof *order);
    for (int p = 0; p < NPK; p++) {
        int16_t pcm[FRAME * 2];
        for (int i = 0; i < FRAME; i++) pcm[i * 2] = pcm[i * 2 + 1] = (int16_t)(8000 * sin(2 * 3.14159265358979 * 440 * (p * FRAME + i) / 48000.0));
        pkn[p] = opus_encode(enc, pcm, FRAME, pk[p], 400);
        at[p] = p * 20 + (int)(ct_rand() % 61);  /* приход: время отправки + джиттер */
        order[p] = p;
    }
    opus_encoder_destroy(enc);
    for (int i = 1; i < NPK; i++) for (int j = i; j > 0 && at[order[j]] < at[order[j - 1]]; j--) { int t = order[j]; order[j] = order[j - 1]; order[j - 1] = t; }
    Src s;
    memset(&s, 0, sizeof s);
    s.dec = opus_decoder_create(48000, 2, &e);
    s.fifo = xmalloc(FIFO_FRAMES * 2 * sizeof(int16_t));
    s.pcm = xmalloc(5760 * 2 * sizeof(int16_t));
    int32_t *acc = xcalloc(4800 * 2, sizeof *acc);
    int16_t *out = xmalloc((size_t)(48 * 5000) * sizeof(int16_t));
    long nout = 0, devq = 0;
    int ip = 0, t = 0;
    *jumps = *gaps = *dev_empty = 0;
    while (t < NPK * 20 + 400) {
        int dt = 14 + (int)(ct_rand() % 21);    /* такт 14..34 мс */
        t += dt;
        while (ip < NPK && at[order[ip]] <= t) {   /* пришедшие пакеты (3 % потеряно) */
            int p = order[ip++];
            if (ct_rand() % 100 < 3) continue;
            src_rx(&s, (u16)(1000 + p), pk[p], pkn[p], t);
        }
        src_pend_tick(&s, t);
        long eat = (long)dt * 48;               /* устройство сыграло своё */
        if (devq < eat && t > 200 && t < NPK * 20) (*dev_empty)++;
        devq = devq > eat ? devq - eat : 0;
        int want = OUT_TARGET - (int)devq;
        if (want > 4800) want = 4800;
        if (want <= 0) continue;
        memset(acc, 0, (size_t)want * 2 * sizeof(int32_t));
        src_pull(&s, acc, want, 256);
        for (int i = 0; i < want && nout < 48 * 5000; i++) out[nout++] = soft_clip(acc[i * 2]);
        devq += want;
    }
    /* разбор: от первого звука до конца речи */
    long a = 0;
    while (a < nout && abs(out[a]) < 500) a++;
    long b = a + 48 * 3500 < nout ? a + 48 * 3500 : nout;
    int zr = 0;
    for (long i = a + 1; i < b; i++) {
        if (abs(out[i] - out[i - 1]) > 2500) (*jumps)++;
        if (abs(out[i]) < 50) { if (++zr == 240) (*gaps)++; } else zr = 0;
    }
    *played = b - a;
    opus_decoder_destroy(s.dec);
    free(s.fifo);
    free(s.pcm);
    free(out);
    free(acc);
    free(pk); free(pkn); free(at); free(order);
}
int voice_selftest(void (*check)(bool ok, const char *what)) {
    {
        int jumps, gaps, empty;
        long played;
        cont_test(&jumps, &gaps, &empty, &played);
        char w[320];
        snprintf(w, sizeof w, "треск приёма: синус через кодек->кольцо->вывод, джиттер 60 мс, потери 3 %%: обрывов %d, пауз %d, опустошений устройства %d (сыграно %.1f с)",
                 jumps, gaps, empty, played / 48000.0);
        check(jumps == 0 && gaps == 0 && empty == 0 && played > 48 * 3000, w);
    }
    {   /* ревью 18 М1/М2: после кадра тишины PLC не досочиняет хвост; залп больше кольца срезается целыми кадрами */
        int e;
        Src s;
        memset(&s, 0, sizeof s);
        s.dec = opus_decoder_create(48000, 2, &e);
        s.fifo = xmalloc(FIFO_FRAMES * 2 * sizeof(int16_t));
        s.pcm = xmalloc(5760 * 2 * sizeof(int16_t));
        int16_t *fr = xcalloc(FRAME * 2, sizeof(int16_t));
        for (int i = 0; i < FRAME; i++) fr[i * 2] = fr[i * 2 + 1] = (int16_t)(8000 * sin(2 * 3.14159265358979 * 440 * i / 48000.0));
        for (int i = 0; i < 5; i++) fifo_push(&s, fr, FRAME);
        int32_t *acc = xcalloc(4800 * 2, sizeof *acc);
        src_pull(&s, acc, FRAME * 2, 256);       /* играет */
        src_rx(&s, 100, NULL, -1, 0);            /* тишина: конец фразы */
        u32 u0 = s.st.underruns;
        memset(acc, 0, 4800 * 2 * sizeof *acc);
        src_pull(&s, acc, 4800, 256);            /* кольцо (60 мс) кончилось — PLC не нужен */
        bool m1 = s.st.underruns == u0 && !s.playing && s.quiet;
        src_rx(&s, 101, NULL, 0, 0);
        /* залп: кольцо почти полное, ещё 120 мс сверху — сдвиг читающей позиции кратен кадру (20 мс) */
        s.n = 0; s.rd = 0; s.quiet = false;
        for (int i = 0; i < 6; i++) fifo_push(&s, fr, FRAME);
        fifo_push(&s, fr, 720);                  /* 135 мс: ниже порога src_trim (140 мс), но 120 мс сверху не влезут */
        int rd0 = s.rd, n0 = s.n;
        int16_t *big = xcalloc(5760 * 2, sizeof(int16_t));
        fifo_push(&s, big, 5760);
        int moved = (s.rd - rd0 + FIFO_FRAMES) % FIFO_FRAMES;
        bool m2 = moved % FRAME == 0 && s.n <= FIFO_FRAMES && s.n == n0 + 5760 - moved && moved > 0;
        free(big); free(fr); free(s.fifo); free(s.pcm); free(acc);
        opus_decoder_destroy(s.dec);
        char w[200];
        snprintf(w, sizeof w, "приём: после кадра тишины без PLC-хвоста; залп больше кольца — срез целыми кадрами (сдвиг %d)", moved);
        check(m1 && m2, w);
    }
    {   /* зрительский пребуфер: после каждого обрыва старт ждёт доп. 20 мс (до 120 мс) - вспышки джиттера узкого места не рвали звук */
        int e;
        Src s;
        memset(&s, 0, sizeof s);
        s.dec = opus_decoder_create(48000, 2, &e);
        s.fifo = xmalloc(FIFO_FRAMES * 2 * sizeof(int16_t));
        s.pcm = xmalloc(5760 * 2 * sizeof(int16_t));
        int16_t *fr = xcalloc(3 * FRAME * 2, sizeof(int16_t));   /* ниже fifo_push до 3*FRAME кадров */
        for (int i = 0; i < FRAME; i++) fr[i * 2] = fr[i * 2 + 1] = (int16_t)(8000 * sin(2 * 3.14159265358979 * 440 * i / 48000.0));
        int32_t *acc = xcalloc(9600 * 2, sizeof *acc);
        s.quiet = true;                          /* без PLC: чистый недобор — как после обрыва сети */
        fifo_push(&s, fr, FRAME);
        bool w0 = !src_pull(&s, acc, 4800, 256);                 /* 20 мс ниже порога 40 мс - молчим */
        fifo_push(&s, fr, 2 * FRAME);
        src_pull(&s, acc, 4800, 256);            /* 60 мс >= 40: играет, недобор -> стоп и +20 мс к порогу */
        bool g1 = s.st.stops == 1 && s.prebuf == 48 * 20;
        fifo_push(&s, fr, FRAME);
        bool w1 = !src_pull(&s, acc, 4800, 256);                 /* 20 мс ниже нового порога 60 мс - снова молчим */
        fifo_push(&s, fr, 3 * FRAME);
        src_pull(&s, acc, 4800, 256);            /* снова стоп: порог 80 мс */
        bool g2 = s.st.stops == 2 && s.prebuf == 2 * 48 * 20;
        for (int i = 0; i < 10; i++) {           /* обрывы подряд: порог растёт до кэпа 120 мс и дальше не растёт */
            int need = (PREBUF + s.prebuf) / FRAME + 1;
            for (int k = 0; k < need; k++) fifo_push(&s, fr, FRAME);
            src_pull(&s, acc, 9600, 256);
        }
        bool cap = s.prebuf == 48 * 120;
        int stops = s.st.stops;
        opus_decoder_destroy(s.dec);
        free(fr); free(s.fifo); free(s.pcm); free(acc);
        char w[200];
        snprintf(w, sizeof w, "приём: пребуфер зрителя - старт после обрыва ждёт +20 мс, кэп +120 мс (обрывов %d, порог дошёл до кэпа)", stops);
        check(w0 && g1 && w1 && g2 && cap, w);
    }
    {   /* шумоподавление: «речь» (гармоники с плавающим тоном 120..180 Гц, слоги 180 мс / паузы 120 мс) + белый
         * шум, 4 с кадрами по 20 мс. Чистый синус оба подавителя честно считают стационарным шумом, поэтому — слоги.
         * Оценка по последним 2 с: шум — энергия в паузах (вых/вх), «речь» — энергия в слогах (вых/чистая),
         * обрывы, процессор и память. */
        int was = voice_ns_mode();
        enum { NSEC = 4, NS_TOTAL = 48000 * NSEC };
        int16_t *in = xmalloc(NS_TOTAL * sizeof(int16_t)), *out = xmalloc(NS_TOTAL * sizeof(int16_t));
        int16_t *clean = xmalloc(NS_TOTAL * sizeof(int16_t));
        ct_rng = 7;
        double ph = 0;
        for (int i = 0; i < NS_TOTAL; i++) {
            double t = i / 48000.0, f0 = 150 + 30 * sin(2 * 3.14159265358979 * 0.7 * t);
            ph += 2 * 3.14159265358979 * f0 / 48000.0;
            int q = i % 14400;                  /* 300 мс: 180 слог + 120 пауза, края 10 мс */
            double env = q >= 8640 ? 0 : q < 480 ? q / 480.0 : q > 8160 ? (8640 - q) / 480.0 : 1;
            double v = 0;
            for (int h = 1; h <= 10; h++) v += sin(h * ph) / h;
            clean[i] = (int16_t)(env * 3500 * v);
            in[i] = (int16_t)(clean[i] + (int)(ct_rand() % 3001) - 1500);
        }
        for (int mode = NS_OFF; mode <= NS_RNNOISE; mode++) {
            VW t = {0};
            voice_ns_set(mode);
            memcpy(out, in, NS_TOTAL * sizeof(int16_t));
            long long c0 = plat_thread_cpu_us(), u0 = plat_now_us();
            for (int f = 0; f + FRAME <= NS_TOTAL; f += FRAME) ns_run(&t, out + f);
            long long c1 = plat_thread_cpu_us(), u1 = plat_now_us();
            int kb = t.ns_kb, cur = t.ns_cur;
            ns_free(&t);
            /* последние 2 с: паузы (середина, без краёв 20 мс) — шум; слоги — «речь» */
            double gin = 0, gout = 0, sc = 0, sout = 0;
            int from = NS_TOTAL - 96000, jumps = 0;
            for (int i = from; i < NS_TOTAL; i++) {
                int q = i % 14400;
                if (q >= 8640 + 960 && q < 14400 - 960) { gin += (double)in[i] * in[i]; gout += (double)out[i] * out[i]; }
                if (q >= 960 && q < 8640 - 960) { sc += (double)clean[i] * clean[i]; sout += (double)out[i] * out[i]; }
                if (i > from && abs(out[i] - out[i - 1]) > 12000) jumps++;
            }
            double noise_db = 10 * log10((gout + 1) / (gin + 1)), tone_db = 10 * log10((sout + 1) / (sc + 1));
            int cpu_pm = u1 > u0 ? (int)((c1 - c0) * 1000 / (NSEC * 1000000LL)) : 0;
            char w[300];
            static const char *const nm[] = { "выкл", "SpeexDSP", "RNNoise" };
            snprintf(w, sizeof w, "шумоподавление %s: шум в паузах %+.1f дБ, «речь» %+.1f дБ, обрывов %d; процессор %.1f %% ядра "
                     "(%lld мс на 4 с), память %d КБ", nm[mode], noise_db, tone_db, jumps, cpu_pm / 10.0, (c1 - c0) / 1000, kb);
            if (mode == NS_OFF) check(cur == NS_OFF && !memcmp(in, out, NS_TOTAL * sizeof(int16_t)), "шумоподавление выкл: звук не меняется");
            else check(cur == mode && noise_db < -6 && tone_db > -6 && jumps == 0, w);
        }
        free(in);
        free(out);
        free(clean);
        voice_ns_set(was);
        check(voice_ns_mode() == was, "шумоподавление: выбор восстановлен (по умолчанию выкл)");
    }
    {   /* №143: ФВЧ 90 Гц — 30 Гц гасит, 1 кГц пропускает */
        VW t = {0};
        int16_t a[4800], b[4800];
        for (int i = 0; i < 4800; i++) { a[i] = (int16_t)(10000 * sin(2 * 3.14159265 * 30 * i / 48000.0)); b[i] = (int16_t)(10000 * sin(2 * 3.14159265 * 1000 * i / 48000.0)); }
        hpf_run(&t, a, 4800);
        VW t2 = {0};
        hpf_run(&t2, b, 4800);
        double ea = 0, eb = 0;
        for (int i = 2400; i < 4800; i++) { ea += (double)a[i] * a[i]; eb += (double)b[i] * b[i]; }
        double ra = sqrt(ea / 2400), rb = sqrt(eb / 2400);
        char w[120];
        snprintf(w, sizeof w, "№143 ФВЧ 90 Гц: 30 Гц -> %.0f (из 7071), 1 кГц -> %.0f", ra, rb);
        check(ra < 1500 && rb > 6500, w);
    }
    {   /* №145: звуки — синтез без файлов, длительность и уровень */
        int16_t *buf = xcalloc(48000 * 3, sizeof *buf);   /* в куче: 288 КБ только на время проверки */
        int n1 = sound_synth(SOUND_RING, buf, 48000 * 3), n2 = sound_synth(SOUND_JOIN, buf, 48000 * 3), n3 = sound_synth(SOUND_MSG, buf, 48000 * 3);
        int n4 = sound_synth(SOUND_MUTE, buf, 48000 * 3), n5 = sound_synth(SOUND_UNMUTE, buf, 48000 * 3);
        int pk = 0, pk2 = 0;                       /* pk: зона MSG; pk2: зона гудков микрофона (буфер общий: n4/n5 перезаписали начало) */
        for (int i = 0; i < n3; i++) {
            int v = abs(buf[i]);
            if (i >= n4) { if (v > pk) pk = v; }
            else if (v > pk2) pk2 = v;
        }
        free(buf);
        sound_play(SOUND_JOIN);                   /* в selftest звук фиктивный — устройство не открывается */
        sound_stop();
        sound_play(SOUND_MUTE);                   /* сигнал микрофона: путь через фиктивный вывод */
        sound_stop();
        sounds_enable(false);
        sound_play(SOUND_RING);
        bool off = !SN.thr;
        sounds_enable(true);
        check(n1 == 48 * 2000 && n2 == 48 * 210 && n3 == 48 * 410 && n4 == 48 * 100 && n5 == 48 * 100 && pk > 8000 && pk < 12500 && pk2 > 15000 && off,
              "№145 звуки звонка: синтез (звонок 2 с, вход, сообщение 410 мс, микрофон выкл/вкл по 100 мс громче), громкость заметная, выключение");
        {   /* диагностика «Проверить звук»: выключенные галочки дают причину молчания, включённые - сигнал запускается */
            bool ps = prefs()->sound;
            prefs()->sound = false;
            bool d1 = sound_msg_diag(NULL, 0) != NULL;
            prefs()->sound = ps;
            sounds_enable(false);
            bool d2 = sound_msg_diag(NULL, 0) != NULL;
            sounds_enable(true);
            bool d3 = sound_msg_diag(NULL, 0) == NULL;
            sound_stop();
            check(d1 && d2 && d3, "№145 диагностика звука: выключенные галочки - причина молчания, включённые - сигнал запускается");
        }
    }
    {   /* №69: поток Ogg/Opus кусками -> PCM (без сети и звука) */
        long n = 0;
        double r = 0;
        bool ok = vm_selftest(&n, &r);
        char w[160];
        snprintf(w, sizeof w, "№69 голосовые: Ogg/Opus кусками по 777 байт -> %ld сэмплов (ждали %d), уровень %.0f", n, 50 * 960 - 312, r);
        check(ok && n == 50 * 960 - 312 && r > 1000, w);
    }
    /* Opus: кодирование и декодирование кадра тона */
    int e1, e2;
    OpusEncoder *enc = opus_encoder_create(48000, 2, OPUS_APPLICATION_VOIP, &e1);
    OpusDecoder *dec = opus_decoder_create(48000, 2, &e2);
    bool opus_ok = false;
    if (e1 == OPUS_OK && e2 == OPUS_OK) {
        opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(5));
        int16_t pcm[FRAME * 2], out[FRAME * 2];
        unsigned char pkt[1275];
        int got = 0;
        for (int f = 0; f < 5; f++) {
            for (int i = 0; i < FRAME; i++) pcm[i * 2] = pcm[i * 2 + 1] = (int16_t)(8000 * sin(2 * 3.14159265 * 440 * (f * FRAME + i) / 48000.0));
            int n = opus_encode(enc, pcm, FRAME, pkt, sizeof pkt);
            got = n > 0 ? opus_decode(dec, pkt, n, out, FRAME, 0) : -1;
        }
        double energy = 0;
        for (int i = 0; i < FRAME * 2; i++) energy += (double)out[i] * out[i];
        opus_ok = got == FRAME && energy > 1e9;
    }
    if (enc) opus_encoder_destroy(enc);
    if (dec) opus_decoder_destroy(dec);
    check(opus_ok, "Opus: кадр 20 мс закодирован и декодирован");

    /* AES-256-GCM: расшифровка и отказ на подделке */
    EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
    unsigned char key[32], iv[12] = { 0, 0, 0, 7 }, aad[12] = { 0x80, 0x78 }, msg[40], ct[40], pt[40], tag[16];
    for (int i = 0; i < 32; i++) key[i] = (unsigned char)(i * 7 + 1);
    for (int i = 0; i < 40; i++) msg[i] = (unsigned char)i;
    bool enc_ok = gcm(c, true, key, iv, aad, 12, msg, 40, ct, tag);
    bool dec_ok = enc_ok && gcm(c, false, key, iv, aad, 12, ct, 40, pt, tag) && !memcmp(pt, msg, 40);
    ct[5] ^= 1;
    bool tamper = enc_ok && !gcm(c, false, key, iv, aad, 12, ct, 40, pt, tag);
    EVP_CIPHER_CTX_free(c);
    check(dec_ok, "AES-256-GCM: пакет расшифрован");
    check(tamper, "AES-256-GCM: подделанный пакет отвергнут");

    /* DAVE: сессия MLS и пакет ключей */
    daveSetLogSinkCallback(dave_log_noop);
    DAVESessionHandle s = daveSessionCreate(NULL, "", dave_fail, NULL);
    size_t kpn = 0;
    if (s) {
        daveSessionInit(s, daveMaxSupportedProtocolVersion(), 123456789, "1000");
        uint8_t *kp = NULL;
        daveSessionGetMarshalledKeyPackage(s, &kp, &kpn);
        if (kp) daveFree(kp);
        daveSessionDestroy(s);
    }
    char b[320];
    snprintf(b, sizeof b, "DAVE v%u: сессия MLS создана, пакет ключей %zu байт", (unsigned)daveMaxSupportedProtocolVersion(), kpn);
    check(s && kpn > 0, b);

    /* звук: открыть и закрыть устройства (без воспроизведения) */
    char err[128] = "";
    Audio *a = vopen(O.mic, O.out, err, sizeof err);
    if (a) {
        Waitable w[8];
        int n = audio_waitables(a, w, 8);
        snprintf(b, sizeof b, "звук: устройства открыты (%d ожид. объектов)%s%s", n, err[0] ? "; " : "", err);
        audio_close(a);
        check(true, b);
    } else {
        snprintf(b, sizeof b, "звук: %s (на сервере без звуковой карты это нормально)", err[0] ? err : "нет устройств");
        check(true, b);
    }

    /* смена голоса: тон 440 Гц -> ~352 (ниже) / ~550 Гц (выше), уровень, отсутствие щелчков */
    VoiceFx was = voicefx_get();
    double f_lo = 0, f_hi = 0, lv_lo = 0, lv_hi = 0;
    bool jumps_ok = true;
    fx_measure(VFX_LOW, &f_lo, &lv_lo, &jumps_ok);
    fx_measure(VFX_HIGH, &f_hi, &lv_hi, &jumps_ok);
    double f_off = 0, lv_off = 0;
    fx_measure(VFX_OFF, &f_off, &lv_off, &jumps_ok);
    snprintf(b, sizeof b, "смена голоса: 440 Гц -> ниже %.0f Гц, выше %.0f Гц, выкл %.0f Гц; уровень %.0f%% / %.0f%%",
             f_lo, f_hi, f_off, lv_lo * 100, lv_hi * 100);
    check(f_lo > 330 && f_lo < 375 && f_hi > 520 && f_hi < 580 && f_off > 435 && f_off < 445 &&
          lv_lo > 0.5 && lv_hi > 0.5 && lv_off > 0.99 && lv_off < 1.01, b);
    check(jumps_ok, "смена голоса: без выбросов и щелчков (в т. ч. при переключении режимов)");
    /* стоимость: 3000 кадров (60 с звука) в режиме «выше» */
    {
        int16_t fr[FRAME];
        for (int i = 0; i < FRAME; i++) fr[i] = (int16_t)(8000 * sin(i * 0.0576));
        voicefx_set(VFX_HIGH);
        i64 t0 = now_ms();
        for (int f = 0; f < 3000; f++) { voicefx_process(fr, FRAME); fr[f % FRAME] ^= 1; }
        i64 dt = now_ms() - t0;
        voicefx_set(VFX_OFF);
        voicefx_process(fr, FRAME);
        i64 t1 = now_ms();
        for (int f = 0; f < 3000; f++) voicefx_process(fr, FRAME);
        i64 dt0 = now_ms() - t1;
        snprintf(b, sizeof b, "смена голоса: %.1f мкс на кадр 20 мс (%.3f%% ядра), выкл %.1f мкс",
                 dt * 1000.0 / 3000, dt * 1000.0 / 3000 / 20000 * 100, dt0 * 1000.0 / 3000);
        check(dt < 3000, b);                     /* < 1 мс на кадр с огромным запасом */
    }
    voicefx_set(was);

    /* SOCKS5 UDP: заголовок датаграммы и строгий разбор ответа реле */
    {
        Socks sx;
        socks_reset(&sx);
        sx.ready = true;
        sx.dst_ip[0] = 1; sx.dst_ip[1] = 2; sx.dst_ip[2] = 3; sx.dst_ip[3] = 4;
        sx.dst_port[0] = 0xC3; sx.dst_port[1] = 0x50;          /* 50000 */
        unsigned char p[64], q[64];
        int k = socks_wrap(&sx, "abc", 3, p, sizeof p);
        bool ok = k == 13 && !p[0] && !p[1] && !p[2] && p[3] == 1 && p[4] == 1 && p[7] == 4 && p[8] == 0xC3 && !memcmp(p + 10, "abc", 3);
        ok = ok && socks_unwrap(&sx, p, k) == 10;
        memcpy(q, p, (size_t)k); q[2] = 1;                       /* фрагмент */
        ok = ok && socks_unwrap(&sx, q, k) < 0;
        memcpy(q, p, (size_t)k); q[9] ^= 1;                      /* чужой порт */
        ok = ok && socks_unwrap(&sx, q, k) < 0;
        memcpy(q, p, (size_t)k); q[6] ^= 1;                      /* чужой адрес */
        ok = ok && socks_unwrap(&sx, q, k) < 0;
        memcpy(q, p, (size_t)k); q[0] = 1;                       /* RSV */
        ok = ok && socks_unwrap(&sx, q, k) < 0;
        ok = ok && socks_unwrap(&sx, p, 9) < 0;                  /* обрезан */
        memcpy(q, p, (size_t)k); q[3] = 3; q[4] = 200;           /* домен длиннее пакета */
        ok = ok && socks_unwrap(&sx, q, k) < 0;
        memcpy(q, p, (size_t)k); q[3] = 9;                       /* неизвестный тип адреса */
        ok = ok && socks_unwrap(&sx, q, k) < 0;
        ok = ok && socks_wrap(&sx, p, 60, q, sizeof q) < 0;     /* не влезает */
        sx.ready = false;
        ok = ok && socks_wrap(&sx, "abc", 3, q, sizeof q) < 0 && socks_unwrap(&sx, p, k) < 0;
        check(ok, "SOCKS5 UDP: заголовок, отказ на фрагментах, чужом источнике и обрезанных пакетах");
    }

    panic_selftest(check);
    return 0;
}

#ifdef ASTRA_VIDEO
#include "voice_stream.c"                       /* соединение трансляции экрана: тот же код шлюза и DAVE, свой поток */
#include "voice_cam.c"                          /* камера в основном соединении: отправка и приём */
#endif
