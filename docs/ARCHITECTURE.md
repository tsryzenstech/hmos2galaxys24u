# Come funziona il port

## Partenza

- **Donatore**: Huawei Pura 70 (Kirin 9010), HarmonyOS 5.1 = OpenHarmony 5.0/5.1 + servizi Huawei.
- **Destinazione**: Samsung Galaxy S24 Ultra SM-S928B "e3q" con Snapdragon 8 Gen 3 (SM8650 "pineapple"):
  - GPU Adreno 750;
  - WiFi e Bluetooth WCN785x (FastConnect 7800);
  - pannello Samsung S6E3HAF 1440x3120, LTPO 1-120 Hz;
  - aptica Cirrus CS40L26;
  - audio AudioReach (WCD939x, WSA884x).

  Kernel di One UI: android14-6.1 GKI. **Bootloader bloccato**, con root tramite KernelSU.

Come su sweet, lo userspace HarmonyOS (system, sys_prod, chip_prod, cust, patch) gira quasi intatto, mentre quello
che parla con hardware Kirin vive in `/vendor` e viene sostituito o spento dalle patch. Cambia tutto quello che sta
sotto: niente kernel proprio, niente partizioni, niente boot.

## Da hmos2sweet a hmos2galaxys24u

| hmos2sweet | hmos2galaxys24u | Perché |
|---|---|---|
| kernel LineageOS 4.14 + patch 0001-0013 | kernel di One UI + `hmos_compat.ko` (kprobe e tracepoint) | bootloader bloccato |
| `boot.img` + `hmos-preinit` (mappa `super`, poi `init_early`) | `hmos-host` (immagini su loop, poi `init --second-stage` come PID 1 di un namespace) | niente boot, niente `super` |
| `install_clean`/`update_keep_data` (fastboot) | image set + runtime per il fork di OneOS | niente flash |
| `fstab.sweet` (userdata, cache, dsp) | `fstab.e3q` (`/data` è `data/userdata.img`, già montata) | le partizioni di One UI non si toccano |
| composer DRM/KMS | composer "shm": memfd + `display.sock` + helper del fork | il pannello resta a surfaceflinger |
| allocatore: dumb buffer DRM | allocatore: dma-buf heap; `/dev/dri` nascosto all'ospite | `/dev/dri/card0` è di One UI: una mappatura CPU di un suo dumb buffer dall'ospite manda il kernel in panic (`msm_gem_fault`) |
| audio: tinyalsa + mixer path di sweet | audio: stesso VDI con il backend `pcm_bridge.h` verso `hmos-audio` (AAudio) | la scheda AudioReach è dell'HAL di One UI |
| WiFi: BDF dal kernel (0010/0011), `sweet-rproc` | `wlan0` di One UI spostata nel network namespace di HarmonyOS | driver e firmware li gestisce One UI |
| Bluetooth: WCN3990 `crbtfw/crnv` | WCN785x `hmtbtfw/hmtnv`, UART da `bt.conf` | chip diverso |
| sensori: `hexagonrpcd` + VDI SSC | VDI SSC, socket QRTR dal broker di hmos-host | l'ADSP lo tiene acceso One UI; QRTR esiste solo nel primo network namespace |
| vibrazione: aw8624 in `/sys/class/leds/vibrator` | la stessa interfaccia, emulata dal modulo sul CS40L26 | HAL HarmonyOS invariato |
| USB: gadget configfs per hdc | hdc via TCP + relay di hmos-host + `adb forward` | la USB resta a One UI (adb) |
| RIL e GNSS su QMI/QRTR (patch 42/44) | gli stessi, socket QRTR dal broker; RIL senza dati mobili | il modem e le rmnet restano a One UI |
| PIN lock REE, stub chipset_vsync (patch 46/41) | invariati | indipendenti dal dispositivo |
| IR (43), NFC (45), fotocamera CamX (47) | — | niente IR; NFC e fotocamera sono di One UI (fotocamera: bridge da fare) |
| governor CPU/GPU (patch 14/16) | — | le frequenze le gestisce il fork |
| rmtfs, qrtr-ns, tqftpserv, pd-mapper (patch 30/34) | — | li tiene One UI |
| `hmos.noreboot`, `hmos.permissive` | ospite marcato dal modulo, selinuxfs dell'ospite, protezioni del modulo | vedi sotto |

## Avvio

```
fork di OneOS (root, KernelSU)
  ├─ ferma zygote e system_server di One UI (restano kernel, HAL, surfaceflinger, audioserver, netd, ...)
  ├─ nuovo mount namespace, stage su /data
  ├─ runtime/bin/hmos-host --session-abi 1 --mode takeover ...
  └─ runtime/bin/oneios-display --session ... --takeover   (layer di surfaceflinger)
hmos-host (src/host)
  1. insmod hmos_compat.ko e scrive la /proc/cmdline dell'ospite (hardware=e3q ...)
  2. display.sock: legge il pannello dall'helper (1440x3120 @120), crea il memfd del frame
  3. avvia hmos-audio (bionic, AAudio), il broker QRTR e ferma il wpa_supplicant di One UI
  4. root in session/root:
       system.img → /, vendor.img → /vendor, sys_prod, chip_prod, cust, patch_hw, version, preload
       (erofs su loop in sola lettura); data/userdata.img (ext4) → /data
       /dev: tmpfs con una lista di nodi del telefono (mai i dispositivi a blocchi), permessi dagli
             ueventd.config di HarmonyOS, binderfs nuovo, devpts, /dev/hmos (socket dei bridge)
       /sys: sysfs in sola lettura, scrivibili solo backlight, touch (tsp enabled) e leds/vibrator
       /mnt: tmpfs (su HarmonyOS lo monta la prima fase di init; serve ad appspawn per le sandbox),
       /mnt/data tmpfs condiviso, /storage tmpfs (come MountBasicFs di init: storage_daemon li usa
       per sbloccare l'utente con il PIN)
       bind in sola lettura di /vendor/bt_firmware e /vendor/firmware del telefono, più gli
       `host_binds` di data/hmos.conf (percorsi come li vede hmos-host: la cartella data è /data/data)
  5. clone(UTS|IPC|NET) (il kernel di Samsung non ha CONFIG_PID_NS) e registra il figlio nel modulo
     (ns_pid) prima che esegua qualcosa; il figlio: mount namespace suo, /sys, selinuxfs del guest,
     pivot_root sulla root (non chroot: init fa setns nel proprio namespace e tornerebbe alla root di
     One UI), /proc nuovo, /proc/sys in sola lettura (tranne /proc/sys/net, del namespace dell'ospite), /proc/sysrq-trigger → /dev/null,
     exec /bin/init --second-stage con LD_PRELOAD=/dev/hmos/libhmos_pid1.so
  6. sposta wlan0 (nl80211 SET_WIPHY_NETNS) nel network namespace
init HarmonyOS (seconda fase)
  ├─ /vendor/etc/fstab.e3q (niente da montare: hmos-host l'ha già fatto)
  └─ /vendor/etc/init/hmos2galaxys24u.cfg: comandi e servizi delle patch scelte
```

La prima fase di HarmonyOS (`init_early` del ramdisk) non viene usata: carica SELinux e monta le partizioni,
compiti che qui spettano a hmos-host.

## Il modulo kernel (src/kmod/hmos_compat)

Si aggancia al kernel di One UI con kprobe, kretprobe e tracepoint. Agisce **solo** sui task dell'ospite. Il
kernel di Samsung non ha PID namespace, quindi l'ospite è una famiglia: `hmos-host` registra l'init di
HarmonyOS in `ns_pid` prima che esegua qualcosa, e ogni task che init e i suoi discendenti creano è marcato
alla fork (`wake_up_new_task`). Per il resto del telefono il kernel resta com'era. Le funzioni non esportate
dal GKI le trova con kallsyms. Il modulo va compilato con la configurazione del telefono (`/proc/config.gz`,
BTF e pahole compresi), altrimenti `struct module` non coincide e il kernel va in panic al caricamento
(docs/BUILDING.md).

| Funzione | Come | Era su sweet |
|---|---|---|
| `/dev/access_token_id` | driver di OpenHarmony; token per task in una hash, ereditati alla fork (`wake_up_new_task`), liberati con `__put_task_struct` | 0001 |
| `BINDER_FEATURE_SET`, `BINDER_GET_ACCESS_TOKEN`, `BINDER_GET_SENDER_INFO` | tracepoint `binder_transaction` (lato mittente) e `binder_transaction_received` (lato ricevente); kprobe su `binder_ioctl` risponde ai tre ioctl nuovi | 0001 |
| pid del mittente delle transazioni one-way | kretprobe su `binder_ioctl(BINDER_WRITE_READ)`: corregge `sender_pid` dell'ultima transazione nel buffer | 0009 |
| hmdfs, sharefs | kprobe su `__arm64_sys_mount`: sharefs diventa un bind, hmdfs diventa tmpfs + tre bind (`path_mount`) | 0004/0005 |
| fs-verity, code sign | `fsverity_ioctl_enable` e `FS_IOC_ENABLE_CODE_SIGN` accettati, `FS_VERITY_FL` riportato da `ext4_fileattr_get` (e `vfs_fileattr_get`, che l'LTO di Samsung mette inline in `ioctl_getflags`) | 0006/0007 |
| `/proc/cmdline` | `cmdline_proc_show` risponde con la riga del parametro `cmdline` | parametri di boot |
| vibrazione | `/sys/class/leds/vibrator` (`activate`, `duration`, `state`), riprodotto come `FF_PERIODIC`/`FF_SINE` su `sec_vibrator_inputff` | aw8624 di sweet |
| protezioni | nega `sel_write_load`, finge `sel_write_enforce`, nega (init/finit/delete)_module, swapon, kexec, `BPF_PROG_ATTACH`/`LINK_CREATE`, apertura in scrittura di dispositivi a blocchi che non siano loop | (nuovo) |
| identità di init | `getpid()` = 1 per l'init dell'ospite, `getppid()` = 1 per i suoi figli (kprobe sulle syscall) | PID namespace |
| segnali | `kill(-1)` dall'ospite non esce dall'ospite; `kill`/`tkill`/`tgkill` verso processi di One UI danno ESRCH | PID namespace |
| `reboot(2)` | uccide l'init dell'ospite e scrive in `guest_exit` cosa ha chiesto (1 riavvio, 2 spegnimento), che hmos-host legge | PID namespace |
| fine della sessione | tracepoint `sched_process_exit`: se muore hmos-host (anche SIGKILL) muore tutto l'ospite | PID namespace |
| SELinux dell'ospite | `security_setprocattr` (setcon, setexeccon, setfscreatecon) finge di riuscire; il mount di selinuxfs dà ENODEV; `statfs("/sys/fs/selinux")` riporta `SELINUX_MAGIC` (kretprobe sulla syscall); CAP_MAC_ADMIN (kprobe su `cap_capable`) perché il kernel registri le etichette dei file di HarmonyOS, che la policy di One UI non conosce | (nuovo) |
| `uname()` | release `5.10.43` (parametro `uname_release`): con 6.1 libuv usa io_uring, che il seccomp dell'ospite vieta (SIGSYS in ogni app ArkTS) | kernel 4.14 |

Il binder di HarmonyOS è un'istanza binderfs separata: `samgr` ne è il context manager, senza toccare il
`servicemanager` di One UI.

SELinux del kernel resta quello di One UI, di solito Enforcing. I processi di HarmonyOS girano nel dominio della
sessione (KernelSU) e i loro cambi di dominio sono finti: la policy di One UI non conosce nessun tipo di
HarmonyOS, e init chiude ogni servizio il cui `setexeccon()` fallisce. Le verifiche fatte in user space (samgr per
ogni servizio, i parametri di init) usano un selinuxfs dell'ospite: un tmpfs in `/sys/fs/selinux` con
`enforce` 0, `deny_unknown` 0 e nessuna classe, che il modulo fa passare per selinuxfs. libselinux risponde
quindi "classe sconosciuta, consentito", come su un dispositivo senza policy caricata. Caricare una policy o
cambiare la modalità del telefono resta negato dal modulo.

`getpid()` = 1 serve a init in due punti: rifiuta di partire se non è il PID 1, e tratta come sue solo le
scritture di parametri con pid 1. Il kprobe copre le chiamate dirette alla syscall; `libhmos_pid1.so`
(LD_PRELOAD, solo per init) resta per le versioni di musl che non passano dalla syscall.

## Display e GPU

- **Composer** (`src/display/composer`, VDI OpenHarmony). Il backend `ShmDevice` si attiva se esiste
  `/dev/hmos/display.sock`:
  - riceve da hmos-host il memfd B,G,R,X alla risoluzione del pannello;
  - fa comporre tutti i layer al client (render_service, GPU);
  - a ogni commit copia il client target nel memfd, con sync dma-buf e scambio R/B se serve, e invia un `XHDF`;
  - hmos-host lo inoltra all'helper display del fork, che lo copia nel suo layer di surfaceflinger.

  Solo con `/data/hmos_display_direct` nell'ospite (sperimentale): quando il frame è il solo livello a schermo
  intero di render_service (sotto possono esserci solo livelli di colore pieno), il composer lo accetta come
  "device" e copia quello. Senza il file ogni frame passa dal client target, come prima di stage-v10: con il
  percorso diretto attivo i frame tornati al client non ricevevano il framebuffer di render_service ("GetFramebuffer,
  no availableBuffers"), niente bootanimation e interfaccia ferma. Con il percorso diretto render_service non lo ridisegna più in un
  client target (un passaggio GPU a schermo intero e il lavoro del suo hardware thread a ogni frame). Copia e
  `XHDF` riguardano solo i rettangoli cambiati (dirty region del livello o damage del client target, quando
  render_service li manda; SetDisplayClientDamage, SetLayerColor, SetLayerVisibleRegion e SetLayerMaskInfo restano
  "non supportati" verso render_service); un frame intero al primo frame, dopo un cambio di percorso o di
  dimensione e una volta al secondo. L'helper unisce i rettangoli nel suo damage. Lo scambio R/B usa NEON.
  `/data/hmos_display_full_copy` nell'ospite fa copiare ogni frame intero.

  Il vsync è software a 120 Hz, più il modo virtuale a 60 Hz di sweet per l'HGM. La luminosità va su
  `/sys/class/backlight/panel` (o `panel0-backlight`). Lo spegnimento azzera la luminosità e mette a riposo il touch
  IC di Samsung (`/sys/class/sec/tsp/enabled`), che va risvegliato a mano perché l'HAL input di One UI non c'è.
  Il backend DRM di sweet resta come alternativa.
- **Allocatore** (`src/display/buffer`): buffer da `/dev/dma_heap/qcom,system` (o `system`). Sono dma-buf che
  Mesa importa in KGSL e che il composer mappa. `/dev/dri` non è nell'ospite (`dev_dri=1` in `data/hmos.conf`
  lo rimette): niente ripiego sui dumb buffer di msm_drm.
- **Mesa 26.1** (`src/mesa`): gallium freedreno su KGSL, dall'albero di mesa-for-android-container (l'unico con
  il backend KGSL di gallium), senza la scrittura di `VPC_UNKNOWN_CNTL` che il KGSL degli A7xx protegge
  (docs/BUILDING.md). Le sue tabelle includono FD750 (Adreno 750). Il firmware della GPU l'ha già caricato il
  kernel di One UI.
- Geometria (600 dpi, foro centrale stimato) e politica HGM (120 Hz fisso) sono generati dai file dell'OTA e
  montati con bind sopra `/sys_prod`, come su sweet.

## Boost al tocco

Con il framework di One UI fermo nessuno chiede al governor un boost quando si tocca lo schermo, e i boost di
HarmonyOS vanno a interfacce del kernel Kirin che qui non ci sono. hmos-host legge (senza grab) touchscreen e
penna e per 300 ms dopo ogni evento dà un minimo di utilizzo (`sched_setattr`, `SCHED_FLAG_UTIL_CLAMP_MIN`,
politica e priorità invariate) ai thread di render_service, composer_host, SceneBoard e dei processi nel gruppo
`top-app` dell'ospite. `input_boost=` in `data/hmos.conf`: 0 lo spegne, 1-1024 è il minimo (512).

## Bridge da fare

Gli HAL di One UI restano accesi in una sessione (si fermano solo zygote e system_server). Lo schema è quello
dell'audio: un processo bionic lato One UI avviato da hmos-host (come `hmos-audio`) parla con l'HAL via
`libbinder_ndk`, e un driver HDI dell'ospite gli parla su un socket in `/dev/hmos`.

| Bridge | Lato One UI | Lato HarmonyOS | Fattibilità |
|---|---|---|---|
| NFC | AIDL `android.hardware.nfc.INfc` (NCI) | HDI `ohos.hdi.nfc` `INfcInterface`, anch'esso NCI: quasi 1:1 | la più semplice: lettura tag e HCE; i pagamenti con SE dipendono dall'instradamento |
| eSIM | nessun HAL: QMI UIM (canali logici, `SEND_APDU`) | il RIL (patch 42): `SimOpenLogicalChannel`/`SimTransmitApduLogicalChannel`, poi il servizio eSIM di HarmonyOS | lavoro nel RIL, da provare con un profilo |
| Impronta | AIDL `IFingerprint` (sensore a ultrasuoni): `createSession`, `authenticate` | HDI `ohos.hdi.fingerprint_auth` (esecutore di useriam) al posto di quello Huawei | solo le impronte registrate in One UI (la registrazione chiede un token di Gatekeeper); il sensore potrebbe aspettare l'evento FOD del touch, che di solito passa dal framework |
| Fotocamera | AIDL `ICameraProvider` direttamente (cameraserver chiede permessi a system_server) | HDI `ohos.hdi.camera` (host, device, stream operator) | settimane: stream, buffer copiati tra gralloc e allocatore dell'ospite, metadati, JPEG |
| Volto | lo sblocco col volto di Samsung è nel framework (system_server), non in un HAL | face_auth di Huawei usa il suo TA e la fotocamera 3D | non fattibile |

## TEE assente

Il S24 Ultra ha il TEE di Qualcomm, non iTrustee. Valgono gli stessi stub di sweet:

- `libuserauth_daemon.z.so`: nessuna credenziale, lock screen senza PIN;
- `libhuks_ca_hdi.z.so`: HUKS di OpenHarmony su OpenSSL, chiave radice software.

Non è una protezione: i dati di HarmonyOS sono protetti quanto lo è il file `data/userdata.img` dentro One UI.

## Audio

`src/audio/hmos_audio_vdi.cpp` è il VDI di sweet compilato con `-DHMOS_AUDIO_BRIDGE`. Le chiamate tinyalsa sono
servite da `pcm_bridge.h`:

- ogni stream di HarmonyOS è una connessione a `/dev/hmos/audio.sock` con PCM a 16 bit;
- `hmos-audio`, lato One UI, lo suona o lo registra con AAudio attraverso l'audioserver di One UI (uso media,
  low latency per periodi sotto i 10 ms);
- instradamento, protezione degli altoparlanti e volumi restano di Samsung; i mixer path del VDI non trovano
  controlli e non fanno nulla.

## Rete

hmos-host crea un network namespace per HarmonyOS e ci sposta `phy0`/`wlan0` con nl80211. Così netsys di
HarmonyOS può configurare indirizzi, route e iptables senza toccare la rete di One UI. Il `wpa_supplicant` di One
UI viene fermato (`ctl.stop`): il framework lo riavvia su richiesta quando torna. Quando la sessione finisce il
namespace muore e `wlan0` torna a One UI.

Se il driver rifiuta lo spostamento (wiphy senza `NETNS_OK`), HarmonyOS resta senza WiFi. In quel caso
`netns=host` in `data/hmos.conf` condivide la rete di One UI, con il rischio che le regole di netsys restino
fino al riavvio.

Dati mobili (con la patch 42): le interfacce rmnet dell'IPA restano nel namespace di One UI, e quando il fork
ferma il framework di One UI anche le sue chiamate dati si chiudono. Il RIL dell'ospite apre quindi un PDN suo sul
modem, come su sweet (QMI WDS: bind del mux, IPv4, start network), su un'interfaccia `rmnet_data` libera che
hmos-host sceglie e pubblica in `/dev/hmos/cell_hw` con la coppia di endpoint dell'IPA (`RMNET_IOCTL_GET_EP_PAIR`
su `rmnet_ipa0`, mux id via rtnetlink). Il formato dati dell'endpoint resta quello impostato da One UI. Poi il RIL
chiede a hmos-host, su `/dev/hmos/cell.sock`, di mettere l'indirizzo del PDN su quell'interfaccia. hmos-host
accetta solo quella. L'ospite la raggiunge con una coppia veth: `hmcell0` (10.199.0.1) dalla parte di One UI e
`rmnet_data0` (10.199.0.2) nell'ospite. Il traffico esce con NAT (MASQUERADE), con una regola di policy routing
verso la tabella 1999. Le regole sono inserite in testa alle catene di sistema, così quelle di netd restano come
sono. A fine sessione il client QMI del RIL sparisce e il modem chiude il PDN; regole, `ip_forward`, `rp_filter`
e veth tornano come prima. Se One UI ha ancora una sua interfaccia cellulare attiva e manca `cell_hw`, il veth
passa da quella.

Il RIL non tocca le impostazioni del modem che sono di One UI: modalità operativa (aereo e spegnimento di
HarmonyOS cambiano solo la sua vista), dominio voce, IMS, instradamento degli SMS, profili.

Nel namespace dell'ospite non esistono:

- i socket QRTR: il VDI sensori li chiede al broker di hmos-host (`/dev/hmos/qrtr.sock`, `SCM_RIGHTS`);
- la porta hdc raggiungibile da adb: hmos-host fa da relay tra `127.0.0.1:8710` del telefono e quella dell'ospite.

## Riavvii e crash

La patch 15 resta: SceneBoard e i servizi "critical" che crashano non riavviano il sistema. Su questo telefono un
riavvio di HarmonyOS ricomincerebbe la sessione sul posto: hmos-host smonta e rimonta tutto e riparte, al massimo 8
volte senza arrivare a `ready`, poi torna a One UI. Un crash dell'init di HarmonyOS chiude la sessione e il fork
torna a One UI.

## Sensori, termica, demoni Kirin

- **Sensori** (patch 39): il VDI di sweet parla con il servizio QMI "SNS client" (400) dello SSC: accel, gyro,
  mag, ambient_light, gravity, rotv, game_rv. Sul S24 Ultra l'ADSP e il suo dominio sensori li tiene accesi One
  UI, quindi `hexagonrpcd` non serve.
- **Termica** (patch 36): zone SM8650 (`cpuss-*`, `gpuss-0`, `ddr`, `xo-therm`, `battery`) e la politica di
  sweet. I trip del kernel (giunzioni CPU/GPU/DDR, BCL) restano attivi durante la sessione.
- **Demoni Kirin** (patch 37): come su sweet, non vengono avviati.
