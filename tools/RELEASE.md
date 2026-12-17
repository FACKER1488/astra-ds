# Выпуск релиза форка FACKER1488/astra-ds (Astra DS Video, Windows x64)

Каждый пункт — при каждом релизе, вручную. Сеть во время работы клиента для этого не используется.

## 1. Версия
- [ ] `ASTRA_VERSION` в `src/mc.h` — строго больше прошлого релиза (обновление видит только строго большую версию, отката нет).
- [ ] `ASTRA_VERSION_DISPLAY` для `ASTRA_VIDEO` показывает `X.Y.Z (Beta)`; в манифест и тег идёт строго `X.Y.Z`.
- [ ] Тег обычного релиза на GitHub `vX.Y.Z` — тот же номер.

## 2. Сборка (Windows x64, Git Bash + WinLibs GCC UCRT64)
- [ ] `bash build.sh` → `build/astra-ds-video.exe` (единственная сборка форка; при необходимости `OUT=build-video`).
- [ ] `--version` показывает новую версию; `--imgtest` — 0 FAIL; `--selftest` — 0 FAIL (в этой базе код возврата 57005 — норма).
- [ ] Ветка `main` форка обновлена исходниками ровно этой сборки (только Video) (без `main.c.bak_diag`, бэкапов, ключей и токенов).

## 3. Подпись (ключи — вне репозитория, `$HOME/astra-ds-signing/`, в git не класть)
- [ ] Один раз, если ещё нет: `bash tools/protect_keys.sh` (пароль задаёт владелец; запасной ключ — на отдельный носитель).
- [ ] `bash tools/sign_release.sh ФАЙЛ astra-ds-video win-x64 X.Y.Z` (нужен терминал для пароля ключа; для незашифрованного ключа — `SIGN_PLAIN_OK=1`).
      Скрипт создаст `manifest-astra-ds-video-win-x64.json` и `.json.sig` (Ed25519, 64 сырых байта на точные байты JSON).
- [ ] Проверка встроенным ключом: `ST_UPD_MANIFEST=путь/manifest-astra-ds-video-win-x64.json astra-ds-video.exe --selftest` — строка «манифест из sign_release.sh проходит встроенным ключом» — ok.
      Открытые ключи встроены в `UP_KEYS[2][32]` в `src/update.c`; приватные — только вне репозитория.

## 4. Выкладка на GitHub (FACKER1488/astra-ds)
- [ ] Prerelease с тегом `updates` (target `main`, prerelease=true): вложения `astra-ds-video.exe`,
      `manifest-astra-ds-video-win-x64.json`, `manifest-astra-ds-video-win-x64.json.sig`.
      Клиент всегда качает обновление по `releases/download/updates/...`.
- [ ] Обычный релиз `vX.Y.Z` (target `main`, latest): вложения `astra-ds-video.exe` и `SHA256SUMS.txt`.
      Описание релиза — коротко, по-русски (клиент показывает его в окне обновления, до 4096 байт).
- [ ] Проверить: `releases/latest` отдаёт `vX.Y.Z`; файлы из `updates` доступны; версия и sha256 exe совпадают с манифестом.
