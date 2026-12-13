# Componenti e licenze

hmos2galaxys24u è un fork di hmos2sweet (stesso autore e stesse licenze per le parti in comune).

| Percorso | Origine | Licenza |
|---|---|---|
| `hmos2galaxys24u.py`, `lib/`, `patches/*/patch.json`, `patches/*/hook.py`, `tools/`, `build/*.sh`, `flash/` | questo progetto | Apache-2.0 |
| `src/host`, `prebuilt/runtime/bin/hmos-host` | questo progetto (protocollo `display.sock` della session ABI 1 del fork OneOS, reimplementato) | Apache-2.0 |
| `src/audio-bridge`, `prebuilt/runtime/bin/hmos-audio` | questo progetto (AAudio dell'NDK Android) | Apache-2.0 |
| `src/kmod/hmos_compat` | questo progetto; il driver access_token_id è di OpenHarmony kernel_linux_5.10 (Huawei) | GPL-2.0 |
| `src/display`, `patches/10-display/files` | derivato da OpenHarmony drivers_peripheral (display) | Apache-2.0 |
| `src/display/hdi-gen` | header generati dalle IDL HDI di OpenHarmony | Apache-2.0 |
| `src/audio/vdi` | header VDI audio di OpenHarmony drivers_peripheral | Apache-2.0 |
| `src/audio/hmos_audio_vdi.cpp`, `src/audio/pcm_bridge.h`, `patches/31-audio/files` | questo progetto (con tinyalsa, BSD-3-Clause, solo nella build per sweet) | Apache-2.0 |
| `src/huks`, `patches/21-huks-software/files` | OpenHarmony security_huks, OpenSSL 3 | Apache-2.0 |
| `src/userauth`, `src/oobe`, `src/idle` | questo progetto | Apache-2.0 |
| `src/mesa`, `patches/11-gpu-mesa/files` | Mesa 3D | MIT |
| `src/sensors/hmos_sensors_vdi.cpp`, `patches/39-sensors-hal/files` | questo progetto | Apache-2.0 |
| `src/sensors/vdi` | header VDI sensori di OpenHarmony drivers_peripheral | Apache-2.0 |
| `src/bluetooth`, `patches/35-bluetooth/files` | questo progetto (sequenza QCA come in Linux btqca/hci_qca) | Apache-2.0 |
| `src/iam`, `patches/46-pin-lock/files` | OpenHarmony drivers_peripheral user_auth 3.0 / pin_auth 2.1 (REE) | Apache-2.0 |
| `src/ril`, `src/gnss`, `patches/42-ril/files`, `patches/44-gnss/files` | hmos2sweet (RIL e GNSS su QMI/QRTR) | Apache-2.0 |
| `src/stubs`, `patches/41-chipset-vsync-stub/files` | hmos2sweet | Apache-2.0 |
| `patches/50-remove-setup-wizard/files`, `patches/60-debug-tools/files` | sqlite | pubblico dominio |
| `build/sysroot-base.tar.xz` | musl (MIT), LLVM libc++ (Apache-2.0 with LLVM exception), Linux UAPI (GPL-2.0 WITH Linux-syscall-note), libdrm (MIT) | varie |
| `tools/bin` (scaricato) | sekaiacg/erofs-utils | GPL-2.0 / Apache-2.0 |

Non inclusi:

- immagini o librerie Huawei e Samsung: `hmos2galaxys24u.py` le legge dai pacchetti forniti dall'utente;
- OneOS (fahadalijaved/OneOS, Apache-2.0) e il suo fork con la session ABI 1, che si installano a parte. Da OneOS
  non è stato copiato codice: gli script di sessione derivati da OneLineage non sono riutilizzabili altrove per
  volontà dei loro autori;
- l'helper display di OneOS (`oneios-display`): l'utente lo compila e lo aggiunge al pacchetto runtime con
  `--display-helper`.
- gli input proprietari della patch sperimentale Android (`patches/61-android-window`, spenta di default):
  - `files/lib64/libinstalls.z.so` — derivato della libreria Huawei; la build lo ricava in place dalla stock
    dell'OTA dell'utente (non è distribuito);
  - `files/AnbridgeHost.hap` e `files/AnbridgeLauncher.hap` (bundle `com.zhuoyi.appstore.lite`, di zhuoyi) —
    li compila e firma l'utente dai progetti in `deveco/` col proprio account Huawei (la firma lega il device
    UDID). Il codice proprio del progetto (bridge NAPI, relay, agente `producer/`) è invece incluso (Apache-2.0).
