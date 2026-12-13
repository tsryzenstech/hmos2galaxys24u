# Problemi noti e log

## Leggere i log

Con One UI acceso (anche subito dopo il ritorno) e il debug USB attivo: `get_logs.sh` / `get_logs.bat`.

| File | Contenuto |
|---|---|
| `session_xnuhost.log` | il log di hmos-host della sessione corrente o dell'ultima (nome dato dall'ABI del fork) |
| `logs_xnuhost-*.log` | le 5 sessioni precedenti |
| `switch.log`, `return.log`, `return.outcome`, `control_display.log` | il fork: switch, ritorno, helper display |
| `dmesg.txt` | kernel: righe `hmos_compat:`, `hmos-bt:`, `hmos-sensors:`, `hmos-oobedone:` |
| `hilog.txt` | hilog di HarmonyOS, solo se la sessione è ancora attiva |

Durante una sessione:

```sh
adb forward tcp:8710 tcp:8710 && hdc tconn 127.0.0.1:8710 && hdc shell
```

`verbose=1` in `/data/local/tmp/oneios/data/hmos.conf` aggiunge al log di hmos-host i mount e i permessi.

## Righe utili

- `kernel module hmos_compat loaded`, poi in dmesg `hmos_compat: loaded: N kprobes, ...`: una funzione con
  `kprobe X: -2` è spenta perché il simbolo non c'è nel kernel.
- `binder tracepoints not found`: niente access token nel binder, quindi molti servizi di HarmonyOS rifiutano le
  chiamate. Serve un kernel con i tracepoint di binder.
- `display: the display helper reports the panel at ...` / `no panel report`: l'helper è partito oppure no.
- `display: the guest's composer connected`, poi `guest ready: first frame (composer)`.
- `wifi: phy0 (wlan0) is the guest's` / `moving ... failed`: vedi sotto.
- `refused writing block device` in dmesg: HarmonyOS ha provato a scrivere una partizione del telefono ed è stato
  bloccato. Va bene così, ma dice quale servizio ci ha provato.

## Problemi noti

| Sintomo | Cosa guardare |
|---|---|
| `loading .../hmos_compat.ko failed: Exec format error` / `Invalid argument` | modulo compilato per un altro kernel: rifallo con il sorgente del firmware installato (docs/BUILDING.md) |
| Il telefono si riavvia appena caricato il modulo (panic in `mod_sysfs_setup`) | modulo compilato senza la configurazione del telefono (BTF, `struct module` diversa) o con CRC forzati: docs/BUILDING.md. Dopo il riavvio KernelSU va riattivato |
| `attaching ... to a loop device` riesce ma poi `mount: I/O error` / EIO | immagini con etichetta `shell_data_file`: `tools/stage-label.sh` (docs/ONEOS.md) |
| `kernel module hmos_compat of an earlier session still in use` | una sessione precedente non ha finito lo spegnimento: `rmmod hmos_compat` da One UI |
| hilog: `GetSaWrap SA:N selinux denied`, `check context failed` | il selinuxfs dell'ospite non è attivo: nel log `selinuxfs: the guest's own` deve esserci, e il modulo deve essere quello dello stesso runtime |
| init: `Forbid to set parameter startup.service.ctl.*` per ogni servizio | `getpid()` di init non dà 1: modulo vecchio (senza il kprobe su `__arm64_sys_getpid`) |
| hilog: `random_device failed to open /dev/urandom: Permission denied`, servizi che escono con signal 6 | permessi di `/dev`: nel log devono esserci `/dev: permissions of N nodes from /system/etc/ueventd.config` |
| `loading ... failed: Operation not permitted` | il kernel o il root rifiutano i moduli non firmati |
| Schermo nero, `ready` arriva da `bootevent.boot.completed` | nessun helper display nel runtime (`--display-helper`), oppure il composer non ha trovato `/dev/hmos/display.sock` (hilog: `display back end`) |
| Schermo nero, nessun `ready` entro 600 s | il fork torna da solo a One UI. Cerca l'ultimo `xnuhost E` nel log e `init` in hilog |
| Il fork rifiuta il runtime o l'image set | vedi docs/ONEOS.md, "Cosa controlla il fork": il log `switch.log` dice quale controllo è fallito |
| Panic con `pc : msm_gem_fault` da `RSUniRenderThre` (in `/proc/last_kmsg` dopo il riavvio) | l'ospite ha mappato con la CPU un buffer dumb di msm_drm, il display di One UI. Succede con Mesa ripiegato su `kms_swrast` o con l'allocatore ripiegato sui buffer dumb. Da questa versione `hmos-host` non dà `/dev/dri` all'ospite. Se serve davvero, c'è `dev_dri=1` in `data/hmos.conf` |
| Primo frame, ma il boot non finisce: `bootevent.wms.ready = false`, hilog `FetchInnerBundleInfo not found com.ohos.sceneboard` | il primo avvio dell'ospite si è interrotto mentre BMS installava le app di sistema, e BMS non lo ripete. In `bmsdb.db` `installed_bundle` ha poche righe, e `PreInstallExceptionMgr` elenca le installazioni rimaste a metà. Rinomina `data/userdata.img` (la sessione successiva ne crea uno nuovo) e lascia finire il primo avvio |
| hilog: `HapFileRestorecon fail for path: /data/app/el1/..., errorNo: -13` per ogni bundle, nessuna app di sistema installata | -13 è `SELINUX_RESTORECON_ERROR`: `lsetfilecon()` fallisce perché i tipi di HarmonyOS non esistono nella policy di One UI, e SELinux li accetta solo da un processo con CAP_MAC_ADMIN. Il modulo lo dà ai processi dell'ospite (kprobe su `cap_capable`): serve il modulo dello stesso runtime. Poi rinomina `data/userdata.img` e rifai il primo avvio |
| hilog: `VerifyCode failed due to -770` (installd), poi `install module failed 8519738`: non si installano le app con librerie native, SceneBoard compresa | -770 è `CS_ERR_FSVERITY_NOT_ENABLED`: dopo l'abilitazione (finta) di fs-verity installd rilegge `FS_IOC_GETFLAGS` e non trova `FS_VERITY_FL`. Nel kernel LTO di Samsung `vfs_fileattr_get` è inline in `ioctl_getflags`, quindi il modulo aggiunge il flag in `ext4_fileattr_get`: serve il modulo dello stesso runtime, poi un primo avvio nuovo |
| Primo avvio: `cppcrash-foundation` con `DelayNotify::ExecuteTask` (`mutex lock failed: State not recoverable` o `__ubsan_handle_load_invalid_value`), poi BMS disinstalla SceneBoard (`MarkPreInstallState ... isUninstalled: 1`) | use-after-free nell'RDB di OpenHarmony mentre BMS installa le app: serve la patch 16 (`libnative_rdb` con il task ritardato di DelayNotify spento). Poi rinomina `data/userdata.img` e rifai il primo avvio |
| BMS finisce ma nessuna app parte: hilog `APPSPAWN ... mkdir /mnt/sandbox/ failed` con errno 30, nel log di init `Create directory '/mnt/sandbox' failed, err=30` | `/mnt` deve essere un tmpfs (su HarmonyOS lo monta il primo stadio di init, che la sessione non esegue): lo monta `hmos-host` da questa versione, serve il runtime aggiornato |
| App ArkTS (SceneBoard, settingsdata, ...) e hianalytics muoiono subito: `cppcrash-*` con `Signal:SIGSYS` in `libuv.so(uv__iou_init)` | libuv usa io_uring dal 5.10.186 (lo decide da `uname`), e il seccomp dell'ospite lo vieta. Il modulo fa dire a `uname()` dell'ospite `5.10.43` (parametro `uname_release`): serve il modulo dello stesso runtime |
| Con un PIN impostato la schermata di blocco dice "PIN errato" anche con quello giusto (hilog: `accountmgr ... UnlockAccount ... Failed to activate user key`, `storage_daemon ... PrepareDir ... failed to mkdir, errno 2`) | il PIN è giusto (contatore dei tentativi fermo a 5): fallisce `PrepareStartUser` di storage_daemon, che crea `/mnt/data/<utente>/...` e `/storage/media/<utente>`. Su HarmonyOS `/mnt/data` e `/storage` li monta il primo stadio di init (`MountBasicFs`), che la sessione non esegue: li monta `hmos-host` da questa versione, serve il runtime aggiornato |
| `host_binds` di `data/hmos.conf` senza effetto (l'ospite vede ancora i file di vendor.img) | `hmos-host` vede lo stage montato su `/data`: la cartella `data` dello stage è `/data/data`, non `/data/local/tmp/oneios/data` |
| dmesg: `CP \| Protected mode error \| WRITE \| addr=0x0930a`, poi `gpu fault threshold exceeded` per render_service | Mesa scrive `VPC_UNKNOWN_CNTL`, protetto dal KGSL degli A7xx: serve la build 26.1 di mesa-for-android-container con la patch attuale (docs/BUILDING.md) |
| `wifi: moving phy0 ... failed: Operation not supported` | il driver non permette di cambiare namespace: `netns=host` in `data/hmos.conf`, oppure `wifi=0` |
| Nessun suono | `audio: hmos-audio started` nel log, righe `hmos-audio` (stream aperti) in `session_xnuhost.log`, `HMOS_AUDIO` in hilog |
| AppGallery, servizi Huawei, Petal Maps senza rete (hilog `getNetworkType netId: 0`, `Illegal answers`, `sendto failed, errno id: 1`) mentre ping e dati funzionano | il filtro eBPF di netd di One UI resta attivo nella sessione: con il bit 12 (`BACKGROUND_MATCH`, Android 15) di `map_netd_configuration_map` chiave 0 ogni uid di app non in allowlist è scartato, e senza system_server nessun uid di HarmonyOS ci finisce. Prova: `netprobe UID` (uid 0 e 1000 rispondono, 10500 e 20020019 `sendto: Operation not permitted`). Da rt-v11 hmos-host toglie il bit 12 all'avvio della sessione (log `app network: netd's background chain off for the session`); system_server lo rimette al ritorno a One UI. `netd_background=1` in `data/hmos.conf` lo lascia com'è |
| Bluetooth che non si accende | `hmos-bt:` in dmesg: UART (`bt.conf`), versione del chip, file hmtbtfw/hmtnv |
| Bluetooth che si spegne appena acceso: hilog `hmtnv20.bin not found`, poi `IHciInterface ... Init_ failed`, `startup_timer_expired`, `kill bt hidl abort` e `bluetooth_service` chiuso con il segnale 9 | il S24 Ultra ha solo NVM per scheda (`hmtnv20.b20`, `.b39`, `.b3c`), nessun `.bin`: il VDI legge l'id della scheda (`board id 0x...`) e prende `hmtnv20.b<id>`. Se l'id non arriva usa il primo file `hmtnv20.b*` (`no NVM for this board: using ...`) |
| Bluetooth che si spegne dopo `controller ready at 3 Mbaud`: hilog `Waited 12001 ms for a response to opcode: 0xc03`, poi `blue_host` con SIGSEGV o fermo in `VendorInterface Initialize` | il chip tiene attivo l'in-band sleep di Qualcomm: dopo la prima risposta manda `0xFE` e dopo un secondo di silenzio ignora i comandi finché non riceve `0xFD`. Lo stack di HarmonyOS scrive H4 puro, quindi il VDI gli dà un socket e un thread fa da relay con la UART (sveglia il chip, risponde ai suoi `0xFD`, toglie i byte IBS) e scarta gli eventi rimasti del download (`N stale events dropped`). Il bit di deep sleep dell'NVM (tag 27) resta com'è: spento, il chip non risponde più dopo il download. Prova senza lo stack: `bttest 0 1 3` (con `RELAY=1` passa dal relay) |
| Sensori assenti | `hmos-sensors:` in dmesg: se resta su "waiting for the SSC", il broker QRTR (`/dev/hmos/qrtr.sock`) non ha risposto |
| Vibrazione assente | dmesg: `hmos_compat: vibrator: sec_vibrator_inputff` deve esserci. Se `/sys/class/leds/vibrator` esisteva già, il nodo è stato creato con un altro nome |
| Touch morto dopo lo spegnimento dello schermo | il composer scrive `2,0`/`2,1` in `/sys/class/sec/tsp*/enabled` all'accensione: controlla che il nodo sia tra quelli scrivibili (`sys_rw`) |
| Setup bloccato sulla schermata WiFi | attiva "Remove the setup wizard" (`--no-setup-wizard`) |
| Telefonia, GPS | `hmos-ril`/`hmos-gnss` (QMI) in dmesg; telefonia spenta di default (patch 42) |
| Dati mobili assenti in HarmonyOS | nel log di hmos-host le righe `cell:`: `may start a PDN on rmnet_dataN` all'avvio, poi `the guest's PDN is up`. Le righe `sweet-ril:` (copiate nel log di hmos-host da questa versione) dicono se `start network` è fallito (con la causa 3GPP) e quale APN è stato chiesto. Dati mobili attivi nelle impostazioni di HarmonyOS |
| hilog: `matchedApns is empty`, `numeric is empty`, `SimFile ObtainSimOperator: mncLength invalid` | l'estensione di telefonia di Huawei legge EF_AD, EF_ICCID, GID e SPN dalla "cache" del RIL (`libhril_ext`, richiesta 10010), non con il SIM IO: senza risposta la lunghezza dell'MNC resta indefinita e l'operatore vuoto. Nel log devono esserci `sweet-ril: SIM: cached file 6FAD ...` |
| hilog: `query apns rowCnt = 0`, `telephony.sim.opkey0 = -1` | la chiave dell'operatore (opkey) si cerca con DataShare un secondo dopo che la SIM è pronta, quando l'ability manager non c'è ancora, e la ricerca non si ripete. Il RIL dà la SIM pronta solo dopo `bootevent.boot.completed` (`sweet-ril: SIM: boot completed, the SIM is reported ready`) |
| L'adb di One UI sparisce durante la sessione | i job USB di HarmonyOS scrivono nel configfs del telefono: da questa versione l'ospite ha un `/config` suo (`/config: the guest's own tmpfs` nel log) |
| Luminosità che non cambia | il composer scrive `/sys/class/backlight/*/brightness` con il suo uid: nel log `/sys: N writable nodes opened`. In hilog `backlight .../panel: max_brightness N` per ogni nodo: il composer usa il primo con un valore maggiore di 0 (`panel` del S24 Ultra ha dato 0, e ogni livello diventava 0) e `shm display ..., backlight <nodo> (max N)` dice quale |
| Schermo nero all'avvio (niente bootanimation), oppure luminosità sempre al massimo e telefono caldo | `panel0-backlight` (0..12750) è il nodo vero. Power manager passa la sua luminosità ad alta precisione (circa 217 per passo del livello 0-255), non 0-255: il composer la riporta a livello, poi a nit con la tabella di power manager (223 = 600 nit, il massimo manuale; 255 = 1600) e i nit sul nodo fino al picco del pannello (2600 nit; `/data/hmos_backlight_peak_nits` lo cambia). In hilog `backlight: level N -> M of 12750`. Se il nodo è a 0 all'avvio (sessione chiusa a schermo spento) il composer scrive subito il livello predefinito |
| Widget invisibili, hilog `RSRenderServiceConnectionStub::COMMIT_TRANSACTION non-system callingPid 0 is denied` | le transazioni one-way del renderer dei widget (`com.ohos.formrenderservice`) arrivano a render_service con pid 0: il kretprobe del modulo che lo corregge aveva finito le istanze (ogni thread binder fermo ne tiene una). Serve il modulo di questa versione (8192 istanze). Allo scaricamento dmesg dice `kretprobe binder_ioctl missed N calls` se ne mancano ancora |
| Pochi fps anche se HarmonyOS compone a 120 Hz (`shm: 10 s` con quasi tutti i gap nella colonna 120Hz) | SurfaceFlinger di One UI tiene il pannello LTPO al minimo (`dumpsys SurfaceFlinger`: `activeMode ... vsyncRate=24.00 Hz`): con system_server fermo nessuno imposta la sua politica e il livello dell'helper non chiede una frequenza. Da rt-v12 hmos-host forza il modo alla risoluzione dell'helper e a `panel_hz=` (120; 0 lascia stare) con la transazione 1035 di SurfaceFlinger (log `display: SurfaceFlinger set to ...`). A mano: `service call SurfaceFlinger 1035 i32 7` (1080x2340 a 120 Hz) |
| Blocchi di pixel per un attimo sopra il pulsante toccato | render_service ridisegna solo la parte cambiata e si fida dell'età del buffer di Mesa (in hilog `eglSetDamageRegionKHR is failed`): il patch display spegne `rosen.uni.partialrender.enabled` e `rosen.partialrender.enabled` |
| Scatti, render_service e composer_host alti in `top` | in hilog ogni 10 s `shm: 10 s: N frames (M from render_service's layer), P% of the pixels copied`: M uguale a N vuol dire che il composer copia il livello di render_service senza il secondo passaggio GPU, P basso che copia solo i rettangoli cambiati. Per escludere i rettangoli: `touch /data/hmos_display_full_copy` (dall'ospite, hdc) fa copiare ogni frame intero. M è 0 se `/data/hmos_display_direct` non c'è (predefinito) |
| Niente bootanimation, sfondo sfocato fermo, il tocco sembra morto (getevent vede i tocchi), in hilog `GetFramebuffer, no availableBuffers` | il percorso diretto del composer: togliere `/data/hmos_display_direct` dall'ospite, o un composer di stage-v12 o successivo (lì è spento se il file non c'è) |
| Lag al tocco | `input boost: watching /dev/input/eventN (...)` nel log di hmos-host: per 300 ms dopo ogni tocco render_service, composer_host, SceneBoard e l'app in primo piano hanno un minimo di utilizzo (uclamp). `input_boost=0` in `data/hmos.conf` lo spegne, un altro valore (1-1024) cambia il minimo |
| `cell: rmnet_dataN: address failed (try N)` | l'interfaccia non era pronta subito dopo il bind del modem: hmos-host riprova fino a 6 volte in 1,5 s |
| Fotocamera, impronta, volto, NFC, eSIM | non portati: servono bridge verso gli HAL di One UI (vedi il piano in docs/ARCHITECTURE.md, "Bridge da fare") |

## Tornare a One UI

- **Volume su + Volume giù per 3 s**: ritorno del fork, in place oppure con riavvio.
- **Spegnere HarmonyOS** dal suo menu: hmos-host esce con 0 e il fork torna a One UI.
- Se il telefono non risponde: Power + Volume giù (riavvio forzato di Samsung), poi si riparte da One UI.

I dati di HarmonyOS restano in `/data/local/tmp/oneios/data/userdata.img`. Per ricominciare da zero cancella quel
file.
