# Ricompilare

Tutto si compila su Linux o WSL. Le variabili sono in `build/env.sh`.

> **WSL: attenzione allo spazio.** Il disco virtuale di WSL (`ext4.vhdx`) cresce sul disco dove sta e non si
> restringe da solo. Il 2026-11-20 kernel GKI, OTA estratto e immagini hanno riempito C: fino a 0 byte e WSL ha
> cominciato a dare errori di I/O. Spostare la distribuzione su un disco capiente risolve:
> `wsl --shutdown`, poi `wsl --manage Ubuntu --move D:\WSL\Ubuntu`.
> Servono circa 40 GB: OTA 5,3 GB, immagini estratte 7 GB, alberi temporanei, image set, kernel GKI.

| Cosa | Script | Serve | Nel repository |
|---|---|---|---|
| `hmos-host`, `CameraDaemon` (idle), `hmos-oobedone`, `sqlite3` | `build/build_static.sh` | `aarch64-linux-gnu-gcc` (glibc statica) | sì (`prebuilt/runtime/bin`, `patches/*/files`) |
| `hmos-audio` | `build/build_ndk.sh` | Android NDK r28 (`NDK=`) | sì |
| `hmos_compat.ko` | `build/build_kmod.sh` | kernel GKI AOSP android14-6.1 compilato (sotto) | sì, per S928BXXU6EZIF |
| composer + allocatore, VDI audio, libreria Bluetooth, VDI sensori, RIL, GNSS | `build/build_ohos.sh` | `fetch_oh_sources.sh` (OpenHarmony 5.0.3), un sysroot (`make_sysroot.sh <work>` con l'OTA, oppure `make_stub_sysroot.sh`), clang 15+ e lld | sì |
| stub userauth, HUKS | `build/build_ohos.sh` (`ONLY="userauth huks"`) | come sopra, più i sorgenti HUKS/OpenSSL | sì (build di hmos2sweet) |
| user_auth/pin_auth REE (patch 46) | `build/build_iam.sh` | `IAMLIBS`, header HDI generati (vedi lo script) | sì (build di hmos2sweet iter42) |
| Mesa (libEGL/GLES/gallium) | `build/build_mesa.sh` | `MESA_SRC` (26.1-devel di mesa-for-android-container, con gallium su kgsl; vedi sotto) | sì (senza `VPC_UNKNOWN_CNTL`) |

Senza OTA (è andata così il 2026-11-20):

```sh
export WORK=~/hmos-build/work        # fuori da /mnt/c: servono alcuni GB
REPOS="drivers_interface drivers_peripheral hdf_core graphic_graphic_surface commonlibrary_c_utils communication_ipc   hiviewdfx_hilog hiviewdfx_hitrace third_party_libdrm third_party_bounds_checking_function" build/fetch_oh_sources.sh
build/make_stub_sysroot.sh
HMOS_STUB_SYSROOT=1 ONLY="display audio bt sensors ril gnss" build/build_ohos.sh
```

Note:

- **Tag 5.0.3.** I sorgenti vanno presi da OpenHarmony 5.0.3, non 5.1.0: HarmonyOS 5.x implementa le
  interfacce VDI della 5.0 e la 5.1 ha cambiato quella del composer (`FastPresent`, `UpdateHardwareCursor`).
- **Sysroot di stub.** `make_stub_sysroot.sh` crea un sysroot con librerie vuote che hanno i soname di quelle
  vere. `build/check_imports.py` confronta poi gli import di ogni libreria con la build di hmos2sweet, fatta
  contro le vere librerie HarmonyOS. Una funzione importata solo dalla nuova build deve stare nella libc
  (header musl), altrimenti è un errore.
- **Verificato.** Le 7 librerie compilate:
  - importano in più solo `socket`, `connect`, `send`, `recv`, `recvmsg`, `glob`, `globfree`, `atoi`,
    `strrchr`, `fgets`, `strcspn`;
  - hanno gli stessi `NEEDED` e `SONAME` di hmos2sweet;
  - esportano tutti i simboli che esportava hmos2sweet.

  Il composer non usa `std::string` nel backend shm, apposta.

Con un OTA il sysroot è quello vero. È andata così con `ADY-AL10 5.1.0.128`:

```sh
python3 hmos2galaxys24u.py --ota OTA.zip --patches none --no-pack   # estrae l'OTA in ../work/ota
build/make_sysroot.sh ../work
build/build_ohos.sh                                                # controlla i simboli con check_syms.sh
```

Risultato: tutte le 19 librerie in `patches/*/files` risolvono ogni simbolo contro le librerie dell'OTA
(`check_syms.sh`: 0 mancanti). Ci sono dentro anche quelle prese da hmos2sweet: Mesa, HUKS, userauth, PIN lock
e stub vsync.

**Mesa sull'Adreno 750.** La build 26.1 di hmos2sweet riconosce l'FD750, ma nella sessione ogni submit falliva:
il kernel KGSL del telefono protegge il registro 0x930a (`VPC_UNKNOWN_CNTL` sugli A7xx), che gallium freedreno
scrive in `fd6_emit_restore`. Ne seguono un "CP Protected mode error" nel kernel e `EDEADLK` su ogni submit
successivo.

L'albero è [mesa-for-android-container](https://github.com/lfdevs/mesa-for-android-container), branch
`dev/adreno-main`, al commit `409cc471f2a3`: l'ultimo 26.1.0-devel di quella branch, lo stesso albero di
hmos2sweet. È l'unico con il backend KGSL di gallium freedreno (`src/freedreno/drm/kgsl`). Mesa upstream 26.3
e `external/mesa-droidvm` di OneOS non lo hanno, e lì lo schermo kgsl fallisce. Il KGSL del telefono risponde
a `DRM_IOCTL_VERSION` con ENOTTY: in questo albero `fd_device_new` lo prende per KGSL proprio perché manca la
versione DRM.

```sh
git clone --filter=blob:none -b dev/adreno-main https://github.com/lfdevs/mesa-for-android-container mesa
git -C mesa checkout 409cc471f2a3
MESA_SRC=$PWD/mesa build/build_mesa.sh
```

`src/mesa/0001-*.patch` è fatta su quell'albero:
- aggiunge la piattaforma EGL OHOS;
- aggiunge `ohos` a `meson.options`;
- aggiunge i campi OHOS di `egl_dri2.h` e le costanti `EGL_PLATFORM_OHOS_KHR` 0x34E0 / `EGL_NATIVE_BUFFER_OHOS`
  0x34E1. La patch di hmos2sweet non li conteneva;
- toglie la scrittura di `VPC_UNKNOWN_CNTL` in `fd6_emit.cc`.

`build_mesa.sh`:
- applica la patch se manca `platform_ohos.c`;
- configura con `--wrap-mode=nofallback`, così meson non compila libarchive e libxml2, che servono solo ai
  tool di debug;
- collega zlib a `libshared_libz.z.so` di HarmonyOS. Il `libz.so` del sysroot è un link a libc;
- aggiorna in `patch.json` il nome versionato di `libgallium`.

`make_sysroot.sh` prende ogni libreria dal percorso `lib64` più corto e scarta i moduli ArkTS. Prima
`libutils.z.so` finiva sul modulo NAPI omonimo e il link falliva.

## Il modulo kernel

Un modulo si carica solo nel kernel per cui è stato compilato. Due condizioni:

- **vermagic**: la stringa di versione e le opzioni devono coincidere;
- **CRC dei simboli** (`CONFIG_MODVERSIONS`): ogni simbolo importato deve avere lo stesso CRC del kernel.

Il kernel Samsung è un GKI android14-6.1: per i simboli della KMI, la lista che Google congela, i CRC sono gli
stessi del kernel GKI di Google. Quindi basta il sorgente AOSP, senza quello Samsung:

La configurazione però deve essere **quella del telefono**, non `gki_defconfig`: i CRC coincidono anche con
la seconda, ma la struttura `struct module` no (con BTF del telefono è di 0x440 byte), e un modulo con la
struttura sbagliata manda il kernel in panic in `mod_sysfs_setup` appena caricato (successo sul telefono).

```sh
git clone --depth 1 -b android14-6.1 https://android.googlesource.com/kernel/common ~/hmos-build/common
adb shell su -c "cat /proc/config.gz" > phone-config.gz
cd ~/hmos-build/common
zcat ../phone-config.gz > .config
scripts/config -d TRIM_UNUSED_KSYMS       # il kernel di Samsung esporta simboli che AOSP taglierebbe
make ARCH=arm64 LLVM=1 HOSTCC=gcc HOSTCXX=g++ olddefconfig
make -j$(nproc) ARCH=arm64 LLVM=1 HOSTCC=gcc HOSTCXX=g++ Image modules      # Module.symvers
cd -
S24U_KERNEL=~/hmos-build/common KRELEASE=$(adb shell uname -r) \
  PHONE_KMODS=<cartella con i .ko di /vendor_dlkm e /system_dlkm del telefono> build/build_kmod.sh
```

Note:

- Senza `ld.lld` di sistema serve il clang dell'NDK nel `PATH`; `build/env.sh` lo aggiunge da solo.
- BTF resta acceso, come sul telefono: serve `pahole` (1.25 va bene) nel `PATH`. Se la distribuzione non lo
  ha, basta estrarre il pacchetto `dwarves` in una cartella e mettere nel `PATH` il suo `usr/bin` (e in
  `LD_LIBRARY_PATH` il suo `usr/lib/x86_64-linux-gnu`).
- `PHONE_KMODS` è facoltativo: `build_kmod.sh` confronta i CRC del modulo con quelli dei moduli del telefono
  (`__versions`) e si ferma se ne trova uno diverso. Non forzare mai i CRC a mano: il CRC giusto con la
  struttura sbagliata è proprio il caso del panic.
- `KRELEASE` è la stringa di versione del telefono. Il modulo in `prebuilt/runtime/lib/modules` è compilato
  per `6.1.162-android14-11-34343818-abS928BXXU6EZIF` (firmware S928BXXU6EZIF, dalle note di OneOS). Con un
  altro firmware va ricompilato.

`build_kmod.sh` controlla anche, dopo la compilazione:

- che ogni simbolo importato stia nelle liste KMI (`android/abi_gki_aarch64*`): un simbolo fuori lista non
  esiste nel kernel Samsung. `input_ff_upload`, `input_ff_erase` e `input_inject_event` non ci sono, per
  questo il modulo li cerca con kallsyms;
- che ogni funzione agganciata con kprobe o cercata con kallsyms esista in `System.map`.

Verificato il 2026-11-20:

- compila con `W=1` senza warning, clang 19 dell'NDK;
- vermagic uguale a quello del telefono;
- 73 simboli importati, tutti nella KMI;
- 33 funzioni agganciate o cercate, tutte presenti, nessuna con `NOKPROBE_SYMBOL`.

Questo controllo ha trovato un errore vero: `mnt_user_ns` in 6.1 è `inline`, quindi kallsyms non lo
avrebbe trovato e il caricamento sarebbe fallito.

**Non ancora caricato sul telefono.** Serve un kernel che accetti un modulo non firmato
(`CONFIG_MODULE_SIG_FORCE` spento nel GKI; KernelSU in modalità LKM lo dimostra).

## L'helper display

`oneios-display` (helper, `.so` e `.dex`) appartiene a OneOS (`runtime/display`). Si compila là con `make`, che
richiede NDK, JDK e `d8`. Poi lo si passa con `--display-helper <cartella con i tre file>`.

## Cosa è stato verificato

- `hmos-host`: compila statico per aarch64 senza warning (`-Wall -Wextra`).
- `hmos-audio`: compila con NDK r28 (API 31).
- `hmos_compat.ko`: compilato contro il GKI android14-6.1 per il kernel del telefono. Controllati vermagic, KMI
  e funzioni agganciate (sopra).
- I VDI HarmonyOS: compilati contro gli header di OpenHarmony 5.0.3 e linkati contro le librerie dell'OTA
  5.1.0.128. Controllati simboli, `NEEDED` ed export (sopra).
- Il convertitore:
  - `--list`;
  - `hmos.conf`;
  - pacchetto runtime con l'helper display (checksum verificato);
  - image set dall'OTA `ADY-AL10 5.1.0.128`;
  - `check_built`: tutte le 24 patch hanno i loro file.

Niente è ancora stato eseguito sul telefono.
