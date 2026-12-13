# hmos2galaxys24u

**HarmonyOS 5 (OpenHarmony) sul Samsung Galaxy S24 Ultra (SM-S928B), avviato da OneOS.**

Fork di [hmos2sweet](docs/ARCHITECTURE.md#da-hmos2sweet-a-hmos2galaxys24u) (Redmi Note 10 Pro), allineato alla sua iter42. Come lì, si parte da
un **pacchetto OTA completo di HarmonyOS** (`update_full_base.zip`): lo userspace resta quello Huawei, mentre i
driver Kirin vengono sostituiti da patch selezionabili. Il bootloader del S24 Ultra però resta **bloccato**, quindi
non si flasha niente: niente kernel, `boot.img` o `super`.

HarmonyOS gira **accanto a One UI** con lo stesso meccanismo di [OneOS](https://github.com/fahadalijaved23/OneOS):

1. il fork di OneOS ferma zygote e system_server di One UI. Il kernel e la metà vendor di Samsung (HAL,
   audioserver, surfaceflinger, modem) restano accesi;
2. avvia `hmos-host` in un namespace a parte. `hmos-host` monta le immagini di HarmonyOS da una cartella del
   telefono e avvia l'`init` di HarmonyOS;
3. per tornare a One UI: Volume su + Volume giù per 3 s, oppure spegni HarmonyOS.

> **Progetto sperimentale, mai avviato su un telefono.** Nessuna immagine Huawei o Samsung è inclusa: lo script le
> prende dai pacchetti che fornisci tu. Usa il risultato solo per uso personale.

## Requisiti sul telefono

- Galaxy S24 Ultra **SM-S928B** (Snapdragon 8 Gen 3) con **root tramite KernelSU**: OneOS lo richiede, e lo
  richiede anche il caricamento del modulo kernel. OneOS non ottiene il root da solo e non aggira il bootloader:
  verifica soltanto di girare come root.
- Il **fork di OneOS con la session ABI 1** (`akshaynexus/OneOS`, branch `oneios`). Il OneOS
  originale avvia solo immagini Android già note e rifiuta le altre. Vedi [docs/ONEOS.md](docs/ONEOS.md).
- Il kernel deve accettare un modulo non firmato. È il caso del GKI di Samsung quando KernelSU gira come LKM.
- WiFi acceso in One UI prima dello switch, se vuoi il WiFi in HarmonyOS.

## Stato

Ogni funzione già portata su sweet ha un equivalente qui. Niente è stato ancora provato sul telefono.

| Funzione | Su sweet | Sul S24 Ultra |
|---|---|---|
| Avvio, bootanimation, SceneBoard, launcher | kernel + `hmos-preinit` | 🟡 `hmos-host` + `hmos_compat.ko`: init di HarmonyOS come PID 1 di un suo namespace |
| Display | DRM/KMS, 1080x2400 a 120 Hz | 🟡 1440x3120 a 120 Hz su un layer di surfaceflinger (helper display del fork), luminosità e accensione via sysfs |
| GPU | Mesa freedreno, Adreno 618 | 🟡 stessa Mesa, Adreno 750 (FD750) su KGSL |
| Touch, tasti | evdev | 🟡 evdev, senza grab (la combinazione di ritorno resta del fork) |
| Lock screen con PIN/password senza TEE, HUKS software | user_auth/pin_auth REE di OpenHarmony (iter42) | 🟡 gli stessi binari (patch 46, 20, 21) |
| Audio | tinyalsa sulla scheda sm6150 | 🟡 bridge AAudio (`hmos-audio`) verso l'audioserver di One UI |
| WiFi | BDF dal kernel, `wlan0` del modem | 🟡 `wlan0` di One UI spostata nel network namespace di HarmonyOS |
| Bluetooth | WCN3990 su UART | 🟡 WCN785x "hamilton" su UART: la UART di `bt.conf` va verificata |
| Sensori | SSC via QRTR/QMI + hexagonrpcd | 🟡 SSC via QRTR/QMI: l'ADSP lo tiene acceso One UI, i socket li passa un broker |
| Vibrazione | `/sys/class/leds/vibrator` (aw8624) | 🟡 la stessa interfaccia, emulata dal modulo sul CS40L26 (force feedback) |
| Termica | zone sm6150, politica propria | 🟡 zone SM8650, stessa politica; i limiti del kernel restano di One UI |
| Debug (hdc) | gadget USB | 🟡 hdc via TCP, con `adb forward` (la USB resta di One UI) |
| Prestazioni (governor) | patch 14/16 | ➖ le gestisce il fork (porta le frequenze al massimo per la sessione e le ripristina) |
| Coprocessori (rmtfs, pd-mapper, ...) | patch 30/34 | ➖ non servono: li tiene accesi One UI |
| Batteria | HAL standard su power_supply | 🟡 HAL standard su `power_supply/battery` di Samsung (da verificare) |
| render_service senza il polling del vsync della fotocamera Kirin | stub `libchipset_vsync` | 🟡 lo stesso binario (patch 41) |
| GPS | QMI LOC sul modem | 🟡 lo stesso adattatore, socket QRTR dal broker (patch 44) |
| Telefonia: SIM, rete, chiamate, SMS | RIL proprio, QMI sul modem | 🧪 lo stesso RIL accanto a quello Samsung, che resta attivo; niente dati mobili, perché le interfacce rmnet restano a One UI (patch 42, spenta di default) |
| NFC | NXP PN553 con l'HAL NXP di Huawei | 🔴 chip e HAL diversi, li tiene One UI |
| Telecomando IR | LED IR di sweet | ➖ il S24 Ultra non ha l'IR |
| Fotocamera | CamX di sweet in un ambiente Android isolato (patch 47, test) | 🔴 non ancora: qui lo stack della fotocamera è di One UI. Il piano è un bridge dal camera host di sweet al camera provider di One UI |
| Impronta, sensore di prossimità | 🔴 | 🔴 non ancora |

## Cosa serve sul PC

- **Linux** (oppure **WSL** su Windows) con Python 3.8+, `zstd` e `curl`.
- Circa **25 GB liberi**.
- **OTA HarmonyOS completo** (`update_full_base.zip`). Testato su sweet con HarmonyOS 5.1 del Pura 70.
- I binari sono già in `prebuilt/runtime` e `patches/*/files`:
  - `hmos-host` e `hmos-audio`;
  - `hmos_compat.ko`, compilato per il firmware **S928BXXU6EZIF** (`uname -r` =
    `6.1.162-android14-11-34343818-abS928BXXU6EZIF`). Con un altro firmware si ricompila con
    `build/build_kmod.sh` dal sorgente GKI AOSP, senza bisogno di quello Samsung;
  - i VDI di HarmonyOS (display, audio, Bluetooth, sensori, RIL, GPS), compilati contro OpenHarmony 5.0.3.

  Come ricompilarli è in [docs/BUILDING.md](docs/BUILDING.md).
- L'helper display di OneOS (`runtime/display`, compilato da te: per esempio
  `~/OneOS/runtime/display/build/android`), da passare con `--display-helper`. Senza, la sessione gira a
  schermo nero.

## Uso

```sh
tools/fetch_tools.sh                                  # strumenti EROFS in tools/bin
python3 hmos2galaxys24u.py --ota ~/update_full_base.zip --runtime \
    --display-helper ~/OneOS/runtime/display/build/android
```

Si apre lo stesso menu delle patch di hmos2sweet (numero = attiva/disattiva, `i3` = dettagli, Invio = continua).
Senza menu:

```sh
python3 hmos2galaxys24u.py --ota OTA.zip --patches defaults            # predefiniti
python3 hmos2galaxys24u.py --ota OTA.zip --patches all,-60             # tutto tranne debug-tools
python3 hmos2galaxys24u.py --runtime --display-helper DIR              # solo il pacchetto runtime
python3 hmos2galaxys24u.py --list                                      # elenco patch
```

In `out/` trovi:

| File | |
|---|---|
| `hmos-image-<versione>.tar.zst` | image set: `manifest.json`, `system.img`, `vendor.img`, `sys_prod.img`, ... e `hmos.conf` |
| `hmos-runtime-0.1.0-arm64.tar.zst` + `.sha256` | runtime: `runtime.json`, `bin/hmos-host`, `bin/hmos-audio`, `lib/modules/hmos_compat.ko`, l'helper display |
| `get_logs.sh` / `.bat` | log delle sessioni via adb (One UI acceso) |
| `BUILD_INFO.txt`, `removed/` | versione OTA e patch usate; file tolti dalle immagini (setup wizard) |

## Avvio

1. Copia i due `.tar.zst` sul telefono.
2. Nell'app del fork: importa il runtime e l'image set ("I have the file"). L'app li verifica e li mette in
   `/data/local/tmp/oneios/`.
3. Avvia la sessione. Il primo avvio crea l'immagine dati di HarmonyOS (32 GB sparse, in `.../oneios/data/`) e
   dura qualche minuto.
4. Per tornare a One UI: **Volume su + Volume giù per 3 s**, oppure spegni HarmonyOS. Se qualcosa va storto, il
   fork riavvia in One UI. Riavviare HarmonyOS dal suo menu lo riavvia senza uscire dalla sessione.

I dati di One UI non sono visibili a HarmonyOS. Il modulo kernel impedisce a HarmonyOS di scrivere sulle
partizioni del telefono, di caricare policy SELinux o moduli e di agganciare programmi BPF. HarmonyOS vede `/sys`
e `/proc/sys` in sola lettura, tranne `/proc/sys/net`, che è quello del suo network namespace. Dettagli in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

### Debug

```sh
adb forward tcp:8710 tcp:8710 && hdc tconn 127.0.0.1:8710       # shell di HarmonyOS
./get_logs.sh                                                    # log della sessione, dmesg, hilog
```

Le opzioni di `hmos-host` si possono sovrascrivere in `/data/local/tmp/oneios/data/hmos.conf`: `verbose=1`,
`netns=host`, `wifi=0`, `data_size_mb=...`, `dev_dri=1` (rimette `/dev/dri` nell'ospite, rischio di panic),
`cell_bridge=0` (niente dati mobili per HarmonyOS), `cell_own_pdn=0` (nessun PDN dell'ospite, solo quello di One UI se c'è), `cell_dns=a,b` (DNS se il PDN non ne dà), `own_configfs=0`
(l'ospite vede il configfs del telefono: i suoi job USB staccano l'adb di One UI), `kill_orphan_apps=0`,
`host_binds=src:dst ...` (bind in sola lettura nella root dell'ospite; percorsi come li vede hmos-host: la cartella
`data` dello stage è `/data/data`). Vedi [docs/TROUBLESHOOTING.md](docs/TROUBLESHOOTING.md).

## App Android (patch sperimentale, opt-in)

Nel menu delle patch c'è una voce **spenta di default**:

> **Experimental HWID Patched - Huawei Services Patches (DroiTong, Huawei Apps outside of China)**

Abilitala **solo se la desideri**. Fa comparire le app Android di One UI come finestre HarmonyOS, passando per
**DroiTong** (卓易通) / la via dei servizi Huawei, con il backend `anbridge` (NAPI bridge + relay + un agente
VirtualDisplay lato One UI). È **sperimentale** e non è mai stata provata end-to-end sul telefono; serve solo per
uso personale, e DroiTong e le app Huawei possono essere limitate per regione. Dettagli tecnici in
[patches/61-android-window/BACKEND.md](patches/61-android-window/BACKEND.md) e
[docs/ANDROID_APPS_FEASIBILITY.md](docs/ANDROID_APPS_FEASIBILITY.md).

**Nessun binario proprietario è incluso nel repository.** Quando abiliti la patch, la build se li procura dai
*tuoi* file:

- **`libinstalls.z.so`** (patch al code-sign di `installd`, che rende installabili i bundle sul kernel Samsung
  senza `/dev/code_sign`): è un derivato della libreria Huawei, quindi non è distribuito. La build lo ricava **in
  place dalla libreria stock del tuo OTA** (riscrive gli 8 byte all'ingresso di `DeliverySignProfile`,
  `hook.py:patch_installd`). L'offset è specifico della build di `libinstalls` del tuo OTA; per un OTA diverso va
  ri-derivato (come, in BACKEND.md).
- **Gli HAP per-app** — `AnbridgeHost.hap` (la finestra per ogni app) e il fallback `AnbridgeLauncher.hap`
  (bundle `com.zhuoyi.appstore.lite`, la griglia che DroiTong apre come market) — li **compili e firmi tu** dai
  progetti in [`patches/61-android-window/deveco/`](patches/61-android-window/deveco) con il **tuo** account
  sviluppatore Huawei (la firma DevEco lega il tuo device UDID), e li metti in
  `patches/61-android-window/files/`. Se mancano, la build **avvisa e li salta** (non è un errore): l'immagine si
  costruisce lo stesso, ma quella funzione non sarà preinstallata e potrai installare gli HAP a mano con
  `bm install`.

Il codice **nostro** (il bridge NAPI `libhmos_fusion_manager_napi.z.so`, `hmos-anbridge-relay`, l'agente
`producer/`) è incluso come sorgente e binari. Preinstallare gli HAP come app di sistema richiede anche un
cambio di *fingerprint* BMS, che la patch applica da sé (vedi i commenti in `hook.py`).

## Struttura del repository

```
hmos2galaxys24u.py     convertitore (menu patch, estrazione OTA, image set e runtime per OneOS)
lib/                   moduli Python: OTA Huawei, EROFS, patch, profilo del dispositivo (device.py), pacchetti
patches/NN-nome/       una cartella per patch: patch.json (+ hook.py) + files/ con i binari
  61-android-window/     patch Android/DroiTong (opt-in): BACKEND.md, deveco/ (sorgenti HAP), producer/, fusion_napi/
prebuilt/runtime/      hmos-host, hmos-audio, hmos_compat.ko (S928BXXU6EZIF)
src/
  host/                  hmos-host: il processo della sessione OneOS (session ABI 1)
  kmod/hmos_compat/      modulo kernel: access token, binder, hmdfs, fs-verity, cmdline, vibrazione, protezioni
  audio-bridge/          hmos-audio: AAudio lato One UI
  display/               composer (backend shm per la sessione, DRM per sweet) + allocatore dma-buf heap
  mesa/                  patch Mesa 26.1: piattaforma EGL OHOS
  audio/                 VDI audio: bridge (pcm_bridge.h) o tinyalsa
  bluetooth/ sensors/    VDI Bluetooth (WCN785x/WCN3990) e sensori (SSC via QRTR)
  userauth/ huks/ oobe/ idle/
build/                 script per ricompilare (docs/BUILDING.md)
flash/                 get_logs
docs/                  architettura, integrazione OneOS, patch, compilazione, problemi noti
```

## Licenze

Gli script sono sotto Apache-2.0, il modulo kernel sotto GPL-2.0. Le altre parti hanno licenze proprie, elencate
in [NOTICE.md](NOTICE.md). HarmonyOS, Huawei, Samsung e Galaxy sono marchi dei rispettivi proprietari. OneOS
(`fahadalijaved23/OneOS`) e il suo fork con la session ABI 1 (`akshaynexus/OneOS`) sono progetti di altri autori.
Questo progetto non è affiliato con nessuno di loro.
