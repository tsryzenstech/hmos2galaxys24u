# Avvio tramite OneOS

## Perché OneOS

Il bootloader del S24 Ultra resta bloccato, quindi non si può avviare un kernel diverso né flashare partizioni.
[OneOS](https://github.com/fahadalijaved23/OneOS) (fahadalijaved/OneOS) fa girare un secondo sistema **sopra il
kernel di One UI**:

- ferma zygote e system_server;
- monta il sistema ospite da una cartella;
- lo avvia in un namespace di mount;
- torna a One UI senza riavviare, o con un riavvio se qualcosa va storto.

OneOS **richiede il root** (testato con KernelSU) e lo controlla soltanto: non lo ottiene e non tocca il
bootloader.

## Quale OneOS

Il OneOS originale avvia soltanto sistemi **Android** (un `system.raw` con zygote e system_server propri). Accetta
solo immagini di cui conosce dimensione e SHA-256 (`Images.kt`). HarmonyOS non è Android, quindi non può essere
uno di quei guest.

hmos2galaxys24u usa invece la **session ABI 1** del fork di OneOS scritto per OneOS: `akshaynexus/OneOS`, branch
`oneios`. La sua interfaccia è descritta in `oneos/interface.md` del repository OneOS. Quel fork:

- importa un **pacchetto runtime** (`runtime.json` + binari) e un **image set** (`manifest.json` + file);
- li mette in `/data/local/tmp/oneios/{runtime,image,data,session}`;
- ferma zygote e avvia `runtime.json:xnuhost` in un nuovo mount namespace, con lo stage montato su `/data`;
- avvia l'helper display `runtime/bin/oneios-display`;
- torna a One UI quando il processo finisce, con Volume su + Volume giù o senza `session/ready` entro 600 s.

hmos2galaxys24u produce entrambi i pacchetti. Il campo `xnuhost` di `runtime.json` punta a `bin/hmos-host`.

### Cosa fa hmos-host per rispettare l'ABI

| Regola dell'ABI (sezione 5) | hmos-host |
|---|---|
| restare nel mount namespace con ogni processo | hmos-host resta in quello della sessione. HarmonyOS ha un mount namespace figlio di quello (con `pivot_root` su `session/root`: init fa `setns` nel proprio namespace, e con un `chroot` tornerebbe alla root di One UI), più UTS, IPC e rete propri. Il kernel di Samsung non ha PID namespace: se hmos-host muore, anche per SIGKILL, il modulo uccide tutti i processi di HarmonyOS |
| scrivere solo in `data/` e `session/` | immagini montate in sola lettura, dati di HarmonyOS in `data/userdata.img`, `/sys` e `/proc/sys` in sola lettura per HarmonyOS. Il modulo kernel nega le scritture sui dispositivi a blocchi del telefono |
| `session/ready` al primo frame | al primo flush del composer (oppure a `bootevent.boot.completed`) |
| uscita = ritorno | `reboot` di HarmonyOS (il modulo uccide init e scrive in `guest_exit` cosa è stato chiesto) lo riavvia sul posto, fino a 8 volte senza ready; lo spegnimento o SIGTERM chiude la sessione |
| SIGTERM: 20 s per chiudere | SIGTERM ai processi di HarmonyOS, 5 s, poi SIGKILL a tutti; hmos-audio 1 s, poi SIGKILL; `syncfs` sui dati, smontaggio, `rmmod` (in tutto circa 2 s) |
| niente grab dei tasti, niente thread realtime, niente `/sys/power`, niente reboot | idem |
| righe di log lette dal fork | stesso formato: `[s.ms] xnuhost I ...`, `xnuhost: session ABI`, `guest ready: first frame`, `stopping: ...`, `exit N` |

Le cose che restano a One UI durante la sessione: kernel, init, HAL vendor, surfaceflinger e composer (il pannello),
audioserver, netd, vold, keystore2, modem. HarmonyOS usa le prime tramite i bridge di hmos-host:

- display: memfd + `display.sock`;
- audio: AAudio;
- sensori: broker QRTR;
- hdc: relay TCP;
- WiFi: sposta `wlan0` nel proprio network namespace.

### Cosa controlla il fork (letto in akshaynexus/OneOS, branch `oneios`, 2026-11-20)

`Oneios.kt` (`OneiosManifests.parse`, `pairProblem`) e `oneios_switch.sh`:

- **`runtime.json`**: `format` 1, `version`, `files` (percorsi, dimensioni, SHA-256, modi 0644/0755),
  `session_abi` 1, `xnuhost` (uno dei file, modo 0755, ELF arm64 di root), `image_formats`. Il campo `arch` è
  opzionale, ma se c'è deve valere `arm64`.
- **`manifest.json`**: `format` 1, `version`, `files`. `os`, `device` e `build` non sono controllati.
- **`name`**: è opzionale, ma se c'è deve valere `oneios-runtime` / `oneios-image`. Per questo i nostri pacchetti
  **non hanno `name`**: la loro identità è in `os: "HarmonyOS"` e nella chiave `hmos2galaxys24u`, che il fork
  ignora.
- **Telefono**: su un modello diverso dal S24 Ultra (SM-S928, e3q, SM8650) il fork avvisa ma non rifiuta. Vale per
  ogni guest la spunta "sperimentale" nell'app.
- **Processo e helper**: il nome del processo non è controllato. Il fork riconosce la sessione dal mount namespace
  e dal cgroup. L'helper display è `runtime/bin/oneios-display`, avviato con
  `--session <stage>/session --takeover --wait 60`.
- **Solo cosmetico**: la schermata di avvio del fork dice "Starting iOS 27".

Nessun controllo rifiuta un ospite non iOS che rispetti la session ABI 1. Restano due cose:

- **Cartella di stage**: è condivisa con OneOS (`/data/local/tmp/oneios`). Un image set HarmonyOS sostituisce
  quello iOS. I dati di HarmonyOS (`data/userdata.img`, `data/hmos.conf`) restano finché non li cancelli.
- **Formato dell'image set**: è 1, come quello di OneOS. Per non avviare per errore un image set iOS,
  `hmos-host` rifiuta un `manifest.json` senza `"HarmonyOS"`.

Non letti: `OneiosImport.kt`, `oneios_root.sh` e `Profiles.kt` del fork.

## Senza l'app del fork

L'app serve solo a importare i pacchetti e a premere "avvia". Gli script di sessione del fork
(`oneios_switch.sh`, `oneios_return.sh`, il watcher) restano sul telefono in `/data/local/tmp/oneios` dopo la
prima installazione, e `oneios-tool` di OneOS (`tools/oneios-tool`) li usa via adb. Dal PC, con il telefono
collegato e il root concesso alla shell:

```sh
oneios-tool phone stage runtime <cartella del runtime spacchettato>     # runtime.json + bin/ + lib/
oneios-tool phone stage image   <cartella dell'image set spacchettato>  # manifest.json + immagini + hmos.conf
adb shell su -c "sh /data/local/tmp/oneios/oneios_switch.sh --check"    # deve finire con PREFLIGHT OK
tools/stage-label.sh                                                    # vedi sotto
oneios-tool phone switch --version-code 151
```

Il ritorno resta quello del fork: Volume su + Volume giù, oppure
`adb shell su -c "echo x > /data/local/tmp/oneios/session/return.request"`.

`tools/stage-label.sh` (sul PC, via adb) etichetta le immagini dello stage come
`u:object_r:vold_data_file:s0`. Il driver loop legge i file nel contesto del kernel, e la policy di One UI non
gli permette di leggere `shell_data_file`, l'etichetta che i file hanno dopo un `adb push`: senza questo passo
ogni lettura dai loop dà EIO. hmos-host prova a rietichettarle da solo, ma dentro la sessione `/data/image` è in
sola lettura.

Avviare `hmos-host` a mano, con zygote fermato da te, funziona tecnicamente, ma senza la via di ritorno sicura
del fork (watcher, combinazione di tasti, controlli, riavvio di emergenza). Non è consigliato.
