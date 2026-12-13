#!/bin/bash
# HarmonyOS userspace components, built with ohos-clang against the sysroot:
#   display composer (shm back end for the OneOS session) + buffer VDI (dma-buf heaps), audio VDI (AAudio
#   bridge), Bluetooth vendor library, sensor VDI, user_auth CA stub, software HUKS.
# Needs: make_sysroot.sh and fetch_oh_sources.sh done first; clang/lld 15+, llvm-strip.
set -e
. "$(dirname "$0")/env.sh"
S=$REPO/src; P=$REPO/patches; B=$WORK/ohos; mkdir -p "$B"
O=$OH_SRC
CXX="ohos-clang++ -std=c++17 -O2 -fPIC -Wno-everything"
CC="ohos-clang -O2 -fPIC -Wno-everything"
BCF="$O/third_party_bounds_checking_function/include"
# ONLY="display audio bt sensors userauth huks ril gnss" (default: all) builds a part of them
want() { [ -z "$ONLY" ] || case " $ONLY " in *" $1 "*) return 0;; *) return 1;; esac; }

# ---- libhmos_pid1.so: getpid() == 1 for HarmonyOS' init (no PID namespaces on One UI's kernel)
if want host; then
mkdir -p "$REPO/prebuilt/runtime/lib"
ohos-clang -O2 -fPIC -shared -o "$REPO/prebuilt/runtime/lib/libhmos_pid1.so" "$S/host/hmos-pid1.c" -Wl,-soname,libhmos_pid1.so -lc
llvm-strip "$REPO/prebuilt/runtime/lib/libhmos_pid1.so"
fi

# ---- display: buffer allocator + DRM/KMS composer
if want display; then
HAL_INC="-I$S/display/common -I$S/display/hdi-gen -I$S/display/hdi-gen/display -I$S/display/hdi-gen/display/buffer \
 -I$S/display/hdi-gen/display/composer -I$S/display/hdi-gen/display/graphic/common \
 -I$O/drivers_interface/display/composer/hdifd_parcelable -I$O/drivers_interface/display/composer \
 -I$O/drivers_interface/display -I$O/hiviewdfx_hitrace/interfaces/native/innerkits/include/hitrace_meter \
 -I$O/drivers_interface/display/composer/common/include -I$O/drivers_peripheral/display/buffer/hdi_service/include \
 -I$O/drivers_peripheral/display/composer/hdi_service/include -I$O/drivers_peripheral/display/utils/include \
 -I$O/graphic_graphic_surface/interfaces/inner_api/utils -I$O/hdf_core/interfaces/inner_api/utils \
 -I$O/hdf_core/interfaces/inner_api/osal/shared -I$O/hdf_core/interfaces/inner_api/osal/uhdf \
 -I$O/hdf_core/interfaces/inner_api/hdi -I$O/hdf_core/interfaces/inner_api/hdi/base -I$O/hdf_core/interfaces/inner_api/ipc \
 -I$O/hdf_core/interfaces/inner_api/core -I$O/communication_ipc/interfaces/innerkits/ipc_core/include \
 -I$O/commonlibrary_c_utils/base/include -I$O/hiviewdfx_hilog/interfaces/native/innerkits/include \
 -I$O/third_party_libdrm -I$O/third_party_libdrm/include/drm -I$BCF"
D=$B/display; mkdir -p "$D/obj"
$CXX $HAL_INC -shared -o "$D/libdisplay_buffer_vdi_impl.z.so" "$S/display/buffer/hmos_buffer_vdi.cpp" \
  -Wl,-soname,libdisplay_buffer_vdi_impl.z.so -ldrm -lhilog -lc++ -lc
for f in "$S"/display/composer/src/*.cpp; do
  $CXX -I"$S/display/composer/include" $HAL_INC -c "$f" -o "$D/obj/$(basename "${f%.cpp}").o"
done
ohos-clang++ -shared -o "$D/libdisplay_composer_vdi_impl.z.so" "$D"/obj/*.o -Wl,-soname,libdisplay_composer_vdi_impl.z.so \
  -L"$D" -ldisplay_buffer_vdi_impl.z -ldrm -lhilog -lhdf_utils.z -lsec_shared.z -lhitrace_meter -lutils.z -lc++ -lc
llvm-strip "$D"/*.so
mkdir -p "$P/10-display/files/lib64"
cp "$D"/libdisplay_buffer_vdi_impl.z.so "$D"/libdisplay_composer_vdi_impl.z.so "$P/10-display/files/lib64/"
fi

# ---- audio VDI: the AAudio bridge back end (src/audio/pcm_bridge.h), no tinyalsa needed
if want audio; then
A=$B/audio; mkdir -p "$A"
$CXX -fvisibility=hidden -DHMOS_AUDIO_BRIDGE -I"$S/audio" -I"$S/audio/vdi" -c "$S/audio/hmos_audio_vdi.cpp" -o "$A/vdi.o"
ohos-clang++ -shared -o "$A/libaudio_primary_impl.z.so" "$A/vdi.o" -Wl,-soname,libaudio_primary_impl.z.so   -Wl,--no-undefined -lc++ -lc -lm -ldl
llvm-strip "$A/libaudio_primary_impl.z.so"
mkdir -p "$P/31-audio/files/lib64"; cp "$A/libaudio_primary_impl.z.so" "$P/31-audio/files/lib64/"
fi

# ---- Bluetooth vendor library (WCN785x over the UART of /vendor/etc/hmos/bt.conf)
if want bt; then
ohos-clang -O2 -fPIC -shared -fvisibility=hidden -o "$B/libbt_vendor.z.so" "$S/bluetooth/hmos_bt_vendor.c" \
  -Wl,-soname,libbt_vendor.z.so -ldl -lc
llvm-strip "$B/libbt_vendor.z.so"; mkdir -p "$P/35-bluetooth/files/lib64"; cp "$B/libbt_vendor.z.so" "$P/35-bluetooth/files/lib64/"
fi

# ---- sensor VDI: Snapdragon Sensor Core over QRTR/QMI
# two builds of one source: sensor HDI 2.x (HarmonyOS 5) and 3.x (HarmonyOS 7, -DHMOS_SENSOR_V3)
if want sensors; then
mkdir -p "$P/39-sensors-hal/files/lib64"
for v in 2 3; do
  if [ $v = 3 ]; then def=-DHMOS_SENSOR_V3; out=libhdi_sensor_impl_v3.z.so; else def=; out=libhdi_sensor_impl.z.so; fi
  $CXX -fvisibility=hidden $def -I"$S/sensors/vdi" -I$O/hdf_core/interfaces/inner_api/host/uhdf -I$O/hdf_core/interfaces/inner_api/hdi     -I$O/hdf_core/interfaces/inner_api/utils -I$O/hdf_core/interfaces/inner_api/osal/shared     -I$O/hdf_core/interfaces/inner_api/osal/uhdf -I$O/communication_ipc/interfaces/innerkits/ipc_core/include     -I$O/commonlibrary_c_utils/base/include -c "$S/sensors/hmos_sensors_vdi.cpp" -o "$B/sensors_vdi_$v.o"
  ohos-clang++ -shared -o "$B/$out" "$B/sensors_vdi_$v.o" -Wl,-soname,libhdi_sensor_impl.z.so     -Wl,--no-undefined -lutils.z -lc++ -lc -ldl
  llvm-strip "$B/$out"; cp "$B/$out" "$P/39-sensors-hal/files/lib64/"
done
fi

# ---- user_auth CA stub
if want userauth; then
$CXX -shared -o "$B/libuserauth_daemon.z.so" "$S/userauth/userauth_daemon_stub.cpp" -Wl,-soname,libuserauth_daemon.z.so -lc++ -lc
llvm-strip "$B/libuserauth_daemon.z.so"; cp "$B/libuserauth_daemon.z.so" "$P/20-userauth-no-tee/files/lib64/"
fi

# ---- software HUKS (OpenHarmony security_huks core on OpenSSL)
if want huks; then
H=$B/huks; mkdir -p "$H"
HUKS_SRC=$O/security_huks OPENSSL_INC=$O/third_party_openssl/include BCF=$BCF HILOG_INC=$O/hiviewdfx_hilog/interfaces/native/innerkits/include \
  OUT=$H bash "$S/huks/build.sh"
cp "$H/libhuks_ca_hdi.z.so" "$P/21-huks-software/files/lib64/chipsetsdk/"
fi

# ---- telephony: sweet's RIL vendor library over QMI/QRTR (patch 42), QRTR sockets from hmos-host's broker
if want ril; then
# OpenHarmony 6 headers (HarmonyOS 7): their ops tables only append entries to 5.1's, so the library serves both
RA=$O/telephony_ril_adapter-6
[ -d "$RA" ] || git clone -q --depth 1 -b OpenHarmony-6.0-Release https://github.com/openharmony/telephony_ril_adapter "$RA"
R=$B/ril; mkdir -p "$R" "$P/42-ril/files/lib64"
ohos-clang++ -std=c++17 -O2 -fPIC -Wno-c99-designator -I"$RA/interfaces/innerkits/include" -shared \
  -o "$R/libril_msgtransfer.z.so" "$S"/ril/*.cpp -Wl,-soname,libril_msgtransfer.z.so -lhilog -lc++ -lc
llvm-strip "$R/libril_msgtransfer.z.so"
cp "$R/libril_msgtransfer.z.so" "$P/42-ril/files/lib64/"
fi

# ---- GNSS vendor adapter over QMI LOC (patch 44)
if want gnss; then
mkdir -p "$P/44-gnss/files/lib64"
ohos-clang++ -std=c++17 -O2 -fPIC -fvisibility=hidden -DQMI_LOG_TAG='"HmosGnss"' -DQMI_KLOG_PREFIX='"hmos-gnss: "' \
  -I"$S/ril" -I"$S/gnss" -shared -o "$B/vendorGnssAdapter.so" "$S/gnss/sweet_gnss.cpp" "$S/ril/qmi.cpp" \
  -Wl,-soname,vendorGnssAdapter.so -lhilog -lc++ -lc
llvm-strip "$B/vendorGnssAdapter.so"; cp "$B/vendorGnssAdapter.so" "$P/44-gnss/files/lib64/"
fi

# ---- NFC HDI bridge (patch 48)
if want nfc; then
N_GEN="$WORK/gen_nfc_fp/nfc"
N_STUBS="$WORK/hdi-stubs"
mkdir -p "$B/nfc" "$P/48-nfc/files/lib64" "$N_GEN" "$N_STUBS"
if [ ! -f "$N_GEN/nfc/v1_1/infc_interface.h" ] && [ -x "$WORK/hdi-gen-out/hdi-gen" ]; then
  for idl in nfc/v1_0/NfcTypes.idl nfc/v1_0/INfcCallback.idl nfc/v1_0/INfcInterface.idl nfc/v1_1/NfcTypes.idl nfc/v1_1/INfcInterface.idl; do
    "$WORK/hdi-gen-out/hdi-gen" -l cpp -m ipc -r ohos.hdi:"$O/drivers_interface" -c "$O/drivers_interface/$idl" -d "$N_GEN"
  done
fi
for l in libnfc_stub_1.0.z.so libnfc_stub_1.1.z.so; do
  [ -f "$N_STUBS/$l" ] || cp "$WORK/../work-img7/vendor_tree/vendor/lib64/$l" "$N_STUBS/" 2>/dev/null || true
done
N_INC="-I$N_GEN -I$N_GEN/nfc -I$S/nfc -I$O/hdf_core/interfaces/inner_api/hdi -I$O/hdf_core/interfaces/inner_api/hdi/base \
 -I$O/hdf_core/interfaces/inner_api/ipc -I$O/hdf_core/interfaces/inner_api/core -I$O/hdf_core/interfaces/inner_api/utils \
 -I$O/hdf_core/interfaces/inner_api/osal/shared -I$O/hdf_core/interfaces/inner_api/osal/uhdf \
 -I$O/hdf_core/interfaces/inner_api/host/shared -I$O/hdf_core/interfaces/inner_api/host/uhdf \
 -I$O/communication_ipc/interfaces/innerkits/ipc_core/include -I$O/commonlibrary_c_utils/base/include \
 -I$O/hiviewdfx_hilog/interfaces/native/innerkits/include -I$BCF"
$CXX -fno-rtti $N_INC -shared -o "$B/nfc/libnfc_interface_service_1.1.z.so" "$S/nfc/hmos_nfc_impl.cpp" \
  -Wl,-soname,libnfc_interface_service_1.1.z.so -lhilog -lutils.z -lipc_single.z -lhdf_utils.z -lc++ -lc
$CXX -fno-rtti $N_INC -shared -o "$B/nfc/libnfc_hdi_driver.z.so" "$S/nfc/hmos_nfc_driver.cpp" \
  -Wl,-soname,libnfc_hdi_driver.z.so -L"$N_STUBS" -lnfc_stub_1.1.z -lnfc_stub_1.0.z \
  -lhdf_host.z -lhdf_ipc_adapter.z -lhdf_utils.z -lhdi.z -lipc_single.z -lutils.z -lhilog -lc++ -lc
llvm-strip "$B/nfc/libnfc_interface_service_1.1.z.so" "$B/nfc/libnfc_hdi_driver.z.so"
cp "$B/nfc/libnfc_interface_service_1.1.z.so" "$B/nfc/libnfc_hdi_driver.z.so" "$P/48-nfc/files/lib64/"
fi

# ---- Fingerprint HDI bridge (patch 49)
if want fp; then
F_GEN="$WORK/gen_nfc_fp/fp"
F_STUBS="$WORK/hdi-stubs"
PA="$S/iam/pin_auth/hdi_service"
mkdir -p "$B/fp" "$P/49-fingerprint/files/lib64" "$F_GEN" "$F_STUBS"
if [ ! -f "$F_GEN/fingerprint_auth/v2_0/ifingerprint_auth_interface.h" ] && [ -x "$WORK/hdi-gen-out/hdi-gen" ]; then
  for idl in fingerprint_auth/v2_0/FingerprintAuthTypes.idl fingerprint_auth/v2_0/IExecutorCallback.idl fingerprint_auth/v2_0/ISaCommandCallback.idl fingerprint_auth/v2_0/IAllInOneExecutor.idl fingerprint_auth/v2_0/IFingerprintAuthInterface.idl; do
    "$WORK/hdi-gen-out/hdi-gen" -l cpp -m ipc -r ohos.hdi:"$O/drivers_interface" -c "$O/drivers_interface/$idl" -d "$F_GEN"
  done
fi
[ -f "$F_STUBS/libfingerprint_auth_stub_2.0.z.so" ] || cp "$WORK/../work-img7/vendor_tree/vendor/lib64/libfingerprint_auth_stub_2.0.z.so" "$F_STUBS/" 2>/dev/null || true
F_INC="-I$F_GEN -I$F_GEN/fingerprint_auth -I$S/fp -I$S/iam/compat \
 -I$PA/adaptor/inc -I$PA/common/inc -I$S/iam/pin_auth/common/logs -I$S/iam/pin_auth/common/utils \
 -I$O/hdf_core/interfaces/inner_api/hdi -I$O/hdf_core/interfaces/inner_api/hdi/base \
 -I$O/hdf_core/interfaces/inner_api/ipc -I$O/hdf_core/interfaces/inner_api/core -I$O/hdf_core/interfaces/inner_api/utils \
 -I$O/hdf_core/interfaces/inner_api/osal/shared -I$O/hdf_core/interfaces/inner_api/osal/uhdf \
 -I$O/hdf_core/interfaces/inner_api/host/shared -I$O/hdf_core/interfaces/inner_api/host/uhdf \
 -I$O/communication_ipc/interfaces/innerkits/ipc_core/include -I$O/commonlibrary_c_utils/base/include \
 -I$O/hiviewdfx_hilog/interfaces/native/innerkits/include -I$BCF -I$O/third_party_openssl/include"
F_OBJS=()
for f in "$PA/adaptor/src/adaptor_algorithm.c" "$PA/adaptor/src/adaptor_memory.c" "$PA/adaptor/src/buffer.c" \
  "$PA/common/src/attribute.c" "$PA/common/src/c_array.c" "$S/fp/hmos_fp_tlv.c"; do
  o="$B/fp/$(basename "${f%.c}").o"
  $CC -std=gnu11 -D__OHOS__ $F_INC -c "$f" -o "$o"
  F_OBJS+=("$o")
done
for f in "$S/fp/hmos_fp_executor.cpp" "$S/fp/hmos_fp_service.cpp"; do
  o="$B/fp/$(basename "${f%.cpp}").o"
  $CXX -fno-rtti -D__OHOS__ $F_INC -c "$f" -o "$o"
  F_OBJS+=("$o")
done
ohos-clang++ -shared -o "$B/fp/libfingerprint_auth_interface_service_2.0.z.so" "${F_OBJS[@]}" \
  -Wl,-soname,libfingerprint_auth_interface_service_2.0.z.so -lhilog -lutils.z -lipc_single.z -lhdf_utils.z -lsec_shared.z -lcrypto_openssl.z -lc++ -lc
$CXX -fno-rtti $F_INC -shared -o "$B/fp/libfingerprint_auth_driver.z.so" "$S/fp/hmos_fp_driver.cpp" \
  -Wl,-soname,libfingerprint_auth_driver.z.so -L"$F_STUBS" -lfingerprint_auth_stub_2.0.z \
  -lhdf_host.z -lhdf_ipc_adapter.z -lhdf_utils.z -lhdi.z -lipc_single.z -lutils.z -lhilog -lc++ -lc
llvm-strip "$B/fp/libfingerprint_auth_interface_service_2.0.z.so" "$B/fp/libfingerprint_auth_driver.z.so"
cp "$B/fp/libfingerprint_auth_interface_service_2.0.z.so" "$B/fp/libfingerprint_auth_driver.z.so" "$P/49-fingerprint/files/lib64/"
fi

# ---- every shipped library must resolve all its symbols against its NEEDED libs (hmos2sweet iter31: one
#      undefined C++ symbol in the composer kept the device on the boot logo)
if [ -n "$HMOS_STUB_SYSROOT" ]; then
  # linked against stub libraries (build/make_stub_sysroot.sh): compare the imports with the libraries
  # hmos2sweet built against the real HarmonyOS libraries instead
  python3 "$REPO/build/check_imports.py" "$P"
  echo "HarmonyOS userspace components rebuilt (stub sysroot: relink with make_sysroot.sh before relying on them)"
  exit 0
fi
bad=0
for f in $(find "$P" -name '*.so'); do
  out=$("$REPO/build/check_syms.sh" "$f" "$(dirname "$f")" "$WORK/hdi-stubs" "$WORK/iamlibs-7")
  case "$out" in *" 0 missing;"*) ;; *) echo "$out"; bad=1;; esac
done
[ $bad = 0 ] || { echo "unresolved symbols, not shipping"; exit 1; }
echo "HarmonyOS userspace components rebuilt"
