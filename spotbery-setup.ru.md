# spotbery — Spotify Connect → SoX upsampler → USB DAC на Raspberry Pi 4

Гайд по развёртыванию с нуля. Тракт:

```
Spotify Connect → librespot (pipe, S16, 44.1 kHz)
    → pcmrelay   (gap-filling relay: OUT никогда не пересыхает)
    → sox        (rate -v -L -b 99.7 → 705600 Hz)
    → ALSA hw    → USB DAC
```

Проверено на: RPi4 4GB, Raspberry Pi OS Lite (Bookworm, 64-bit), SMSL SU-1
(AK4493S / XMOS XU-316), Topping L30II, Grado SR80x.

---

## 0. Что понадобится

- RPi4 (или 3B+, но на x16 апсемплинге запаса не будет), **нормальная SD-карта**
  (см. §1 — дохлая карта была первопричиной половины проблем);
- USB DAC, умеющий 705.6 kHz / S32 (либо снизьте цель до 176400 / 352800);
- Ethernet-подключение (см. §2 — WiFi на brcmfmac даёт латентные ямы);
- Spotify **Premium** (Connect и 320 kbps — только для Premium).

---

## 1. Проверка SD-карты (не пропускать)

```bash
dmesg | grep -i mmc0
```

Плохие признаки:

```
mmc0: Problem switching card into high-speed mode!
mmcblk0: mmc0:0001 AS 3.70 GiB (quirks 0x00004000)
```

Такая карта даёт паузы на запись в сотни миллисекунд → underrun'ы →
слышимый треск. Меняйте на класс A1 от известного производителя (16–32 GB).

```bash
vcgencmd get_throttled     # ожидаем 0x0: ни undervoltage, ни троттлинга
```

---

## 2. Сеть

Плохая сеть = буфер плеера высыхает = треск. Два обязательных пункта.

**2.1. Ethernet вместо WiFi.** Встроенный brcmfmac с power save даёт задержки
в секунды. Если роутер далеко — Keenetic (или любой другой) в режиме
**Extender/Adapter** (не WISP! иначе получите вторую подсеть и Spotify Connect
не найдёт устройство: mDNS через NAT не ходит) + кабель в Pi.

```bash
sudo nmcli radio wifi off          # чтобы не было двух ног в одной подсети
ip route                           # default должен идти через eth0
```

**2.2. Проверка PMTUD.** У некоторых провайдеров (у меня — Vatan Telecom, TR)
полноразмерные пакеты от CDN молча теряются:

```bash
ping -c 3 -M do -s 1472 8.8.8.8    # MTU 1500
ping -c 3 -M do -s 1372 8.8.8.8    # MTU 1400
```

Если 1472 не проходит, а 1372 проходит — ставьте MTU:

```bash
nmcli con show                     # узнать имя соединения
sudo nmcli con mod "netplan-eth0" 802-3-ethernet.mtu 1400
sudo nmcli con up "netplan-eth0"
```

Симптом до фикса (в `journalctl -u raspotify`):

```
WARN librespot_audio::fetch::receive] Time to first byte 7074 ms exceeds maximum 1500
WARN librespot_audio::fetch::receive] Throughput 0 kbps lower than minimum 8
```

После — TTFB 25–35 ms, throughput единицы Mbit/s.

---

## 3. Система: «цифротихая» конфигурация

`/boot/firmware/config.txt` — всё лишнее убрать:

```ini
# --- RPi4 headless audio streamer ---
arm_64bit=1
auto_initramfs=1
gpu_mem=16
camera_auto_detect=0
display_auto_detect=0
dtoverlay=disable-wifi
dtoverlay=disable-bt
```

Убрано: `dtparam=audio=on` (встроенный звук не нужен — USB DAC остаётся
единственной картой), `dtoverlay=vc4-kms-v3d`, `max_framebuffers`,
`disable_fw_kms_setup`, секции `[cm4]/[cm5]/[pi5]`.

Ненужные сервисы:

```bash
sudo systemctl disable --now bluetooth hciuart wpa_supplicant
sudo systemctl disable --now triggerhappy triggerhappy.socket ModemManager 2>/dev/null
```

**Не трогать:** `avahi-daemon` (на нём Spotify Connect discovery),
`systemd-timesyncd` (без верного времени умрёт TLS), `NetworkManager`.

### 3.1. CPU governor

Ondemand даёт спорадические underrun'ы на пачечной DSP-нагрузке.
Параметр `cpufreq.default_governor=performance` в cmdline.txt **не работает**
на Raspberry Pi OS (ядро собрано с ondemand по умолчанию). Работает юнит:

```bash
sudo tee /etc/systemd/system/cpufreq-performance.service > /dev/null <<'EOF'
[Unit]
Description=Set CPU governor to performance
After=multi-user.target

[Service]
Type=oneshot
ExecStart=/bin/sh -c 'echo performance | tee /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor'
RemainAfterExit=yes

[Install]
WantedBy=multi-user.target
EOF
sudo systemctl enable --now cpufreq-performance
cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor   # performance
```

### 3.2. IRQ affinity (опционально)

xhci (USB-аудио) на BCM2711 **не переносится** — контроллер BRCM-PCI-MSI не
поддерживает set_affinity, запись даёт EPERM. Поэтому уводим с CPU0 всё
остальное, чтобы xhci остался единственным жильцом:

```bash
sudo tee /etc/systemd/system/irq-affinity.service > /dev/null <<'EOF'
[Unit]
Description=IRQ affinity: eth0 to CPU1 (xhci fixed on CPU0 by platform)
After=multi-user.target

[Service]
Type=oneshot
ExecStart=/bin/bash -c 'for irq in $(grep eth0 /proc/interrupts | cut -d: -f1); do echo 1 > /proc/irq/$irq/smp_affinity_list; done'
RemainAfterExit=yes

[Install]
WantedBy=multi-user.target
EOF
sudo systemctl enable --now irq-affinity
grep eth0 /proc/interrupts     # счётчики должны расти в колонке CPU1
```

---

## 4. Установка софта

```bash
# Raspotify (librespot)
curl -sL https://dtcooper.github.io/raspotify/install.sh | sh

# SoX
sudo apt install -y sox

# сборка pcmrelay
sudo apt install -y build-essential
gcc -O2 -Wall -Wextra -o pcmrelay pcmrelay.c
sudo install -m 755 pcmrelay /usr/local/bin/pcmrelay
```

Узнайте имя вашей карты и убедитесь, что она умеет целевой формат:

```bash
aplay -l
aplay -D hw:CARD=AUDIO,DEV=0 --dump-hw-params /dev/zero   # при остановленном плеере
```

Пользователь для DSP-сервисов:

```bash
sudo useradd -r -s /usr/sbin/nologin -G audio spotsox
```

---

## 5. pcmrelay

**Зачем он.** librespot в pipe-режиме при переключении трека (Next) на ~0.6 c
перестаёт писать в fifo. Последствия: (1) ALSA-underrun и рваные края;
(2) sox читает блокирующе до полного блока — недобранный остаток старого трека
застревает в его буфере и доигрывается **после** паузы («старый трек → тишина →
огрызок старого → новый»); (3) на паузе librespot может закрыть fifo, и sox
получает EOF и умирает.

pcmrelay встаёт между ними и держит инвариант: **читатель OUT, потребляющий не
быстрее номинального темпа, никогда не блокируется на read**. Дыры источника
заполняются тишиной; OUT-fifo увеличен до 256 КБ (≈1.49 c при 44.1/S16/stereo)
и служит резервом; при просадке ниже водяного знака (128 КБ) он доливается
тишиной до полного. IN открывается O_RDWR — писатель может уходить и приходить,
EOF не возникает никогда.

```bash
sudo tee /etc/systemd/system/pcmrelay.service > /dev/null <<'EOF'
[Unit]
Description=pcmrelay gap-filling PCM relay

[Service]
User=spotsox
Group=audio
UMask=0007
RuntimeDirectory=spotpipe
RuntimeDirectoryPreserve=yes
ExecStart=/usr/local/bin/pcmrelay -i /run/spotpipe/in -o /run/spotpipe/out
CPUSchedulingPolicy=fifo
CPUSchedulingPriority=46
CPUAffinity=2
Restart=always
RestartSec=1

[Install]
WantedBy=multi-user.target
EOF
```

`UMask=0007` обязателен: fifo создаются с 0660 сквозь umask, иначе динамический
пользователь raspotify (он в группе audio) не сможет писать в IN.

Телеметрия:

```bash
sudo kill -USR1 $(systemctl show -p MainPID --value pcmrelay)
journalctl -u pcmrelay -n 2 --no-pager
# ... in=... data=... silence=... refills=... gaps=... gap_max=... min_level=...
```

`min_level` — минимальный наблюдённый уровень OUT: запас прочности инварианта.

---

## 6. SoX

```bash
sudo tee /etc/systemd/system/spotsox.service > /dev/null <<'EOF'
[Unit]
Description=SoX upsampler (pcmrelay -> USB DAC)
Requires=pcmrelay.service
After=pcmrelay.service

[Service]
User=spotsox
Group=audio
ExecStart=/usr/bin/sox -q --input-buffer 32768 --buffer 65536 \
  -t raw -r 44100 -b 16 -c 2 -e signed -L /run/spotpipe/out \
  -t alsa hw:CARD=AUDIO,DEV=0 rate -v -L -b 99.7 705600
CPUSchedulingPolicy=fifo
CPUSchedulingPriority=45
CPUAffinity=2
Restart=always
RestartSec=1

[Install]
WantedBy=multi-user.target
EOF
```

Аргументы прямо в `ExecStart`, без `sh -c` и `EnvironmentFile` — так
`/proc/PID/cmdline` всегда совпадает с юнитом (см. §9, грабли).

### Про фильтр

`rate -v -L -b 99.7 705600`: `-v` — very high quality; `-b` — полоса в % от
Найквиста; `-L/-I/-M` — фаза (linear / intermediate / minimum).

Измеренные на RPi4 @1500 MHz пороги для x16 (44.1 → 705.6):

| Фаза | Максимальный `-b`, при котором успевает в реальном времени |
|---|---|
| `-L` linear | 99.7 |
| `-I` intermediate | 99.5 |
| `-M` minimum | 99.0 |

Выше порога sox не успевает: потребляет вход примерно на 13% от номинала,
ALSA сохнет, звука фактически нет. Причина — нелинейная фаза требует
перестройки ядра через преобразование Гильберта, и стоимость нелинейно растёт
в последних долях процента полосы.

Если CPU не хватает (проверяйте `top -p $(pgrep -x sox)`, ожидаемо ~15–20%):
снизьте цель до 352800 — вчетверо дешевле.

---

## 7. Raspotify

`/etc/raspotify/conf` — важные строки (правьте **по месту**, не добавляйте
копии в начало файла: при повторе ключа побеждает последнее вхождение):

```bash
LIBRESPOT_NAME="Rega"                     # имя в Spotify Connect
LIBRESPOT_BITRATE=320
LIBRESPOT_BACKEND=pipe
LIBRESPOT_DEVICE=/run/spotpipe/in
LIBRESPOT_FORMAT=S16
LIBRESPOT_VOLUME_CTRL=fixed
LIBRESPOT_INITIAL_VOLUME=100
LIBRESPOT_DISABLE_AUDIO_CACHE=
LIBRESPOT_DISABLE_CREDENTIAL_CACHE=
LIBRESPOT_QUIET=
#TMPDIR=/tmp                              # закомментировать: трек в tmpfs, не на SD
```

Формат `S16` обязан совпадать с `-b 16` в строке sox. Логин не нужен:
устройство находится через zeroconf, токен приносит клиент Spotify.

Доступ к каталогу с fifo сквозь песочницу raspotify:

```bash
sudo systemctl edit raspotify
```

```ini
[Unit]
Requires=pcmrelay.service
After=pcmrelay.service

[Service]
ReadWritePaths=/run/spotpipe
```

---

## 8. Запуск и проверка

```bash
sudo systemctl daemon-reload
sudo systemctl enable --now pcmrelay spotsox
sudo systemctl restart raspotify
systemctl status pcmrelay spotsox raspotify     # все active
```

Устройство появится в Spotify Connect. Запустите трек и проверьте:

```bash
cat /proc/asound/AUDIO/pcm0p/sub0/hw_params
#   format: S32_LE   rate: 705600   ← тракт собран
top -p $(pgrep -x sox)                          # ~15–20% одного ядра
journalctl -u spotsox -f                        # тишина = нет underrun'ов
```

Переключение трека должно быть бесшовным: старый трек доигрывает резерв и
сменяется новым без пауз и щелчков.

---

## 9. Грабли, на которые я наступил

- **`ps -o args=` обрезает командную строку по ширине терминала.** Час отладки
  «фильтр не работает» ушёл на призрак: аргументы были на месте, их просто не
  было видно. Смотрите `tr '\0' ' ' < /proc/$(pgrep -x sox)/cmdline`.
- **`EnvironmentFile` — не шелл-скрипт.** Значения с пробелами требуют кавычек,
  а кавычки/апострофы **внутри комментариев** ломают разбор файла, и переменная
  молча становится пустой. Лучше вообще не использовать: аргументы в ExecStart.
- **Дубли ключей в `/etc/raspotify/conf`:** побеждает последнее вхождение.
  Вставка «своих» строк в начало файла не отменяет дефолтные ниже.
- **`PrivateTmp=yes` у raspotify:** его `/tmp` — приватный, файлы из
  onevent-скриптов туда и уходят. Используйте `/run/spotpipe`.
- **Raspotify использует `DynamicUser`** — постоянного пользователя `raspotify`
  в системе нет; доступ к fifo решается группой `audio` + UMask.
- **Governor через cmdline.txt не работает** на RPi OS (см. §3.1).
- **`-G` (guard) — глобальная опция sox, а не опция эффекта `rate`:** место ей
  до `-t raw`, внутри `rate` она вызывает usage-ошибку и падение.

---

## 10. Что это даёт и чего не даёт

**Даёт:** непрерывный bit-perfect тракт без underrun'ов, бесшовное
переключение треков, устойчивость к паузам/реконнектам плеера, выбор
интерполяционного фильтра (SoX вместо внутреннего фильтра ЦАПа), измеримую
телеметрию швов.

**Не даёт:** апсемплинг не добавляет информации к 44.1/16 источнику; разница
между фильтрами и кратностями лежит ниже порога слышимости и в слепых тестах,
как правило, не подтверждается. Реально слышимыми были только починенные
дефекты: карта, сеть, underrun'ы, швы на переключении. Если хотите проверить
себя — переключайте варианты вслепую, с выровненной громкостью, и ведите счёт.
