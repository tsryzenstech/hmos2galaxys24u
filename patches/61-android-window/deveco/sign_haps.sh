#!/bin/bash
# sign_haps.sh - build AnbridgeHost + AnbridgeLauncher with hvigor (release) and sign them
# into ../files/ with the OpenHarmony test keys shipped in the DevEco SDK.
#
# The idea was: the HarmonyOS 7 image's /system/etc/security/trusted_root_ca.json
# trusts "OpenHarmony Application Root CA", and trusted_apps_sources.json has an
# "OpenHarmony apps" source (app cert "OpenHarmony Application Release", profile cert
# "OpenHarmony Application Profile Release"). No Huawei key is involved.
# The profiles are release / os_integration / system_basic / hos_system_app.
#
# Runs in Git Bash on Windows with DevEco Studio installed. 123456 is the published
# password of the SDK's test keystore OpenHarmony.p12.
# NOT ACCEPTED ON THE DEVICE (tested 2026-12-09, build 24): HarmonyOS 7's HapVerify answers
# "it do not come from trusted root" for this chain, although trusted_root_ca.json lists the
# same OpenHarmony root (code 9568257, fail to verify pkcs7). The HAPs must be signed with
# the owner's own Huawei developer certificate/profile (DevEco signing). This script only
# documents the OpenHarmony-key attempt; its output does not install.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd -W 2>/dev/null || pwd)"
DEVECO="${DEVECO:-C:/Program Files/Huawei/DevEco Studio}"
L="$DEVECO/sdk/default/openharmony/toolchains/lib"
J="$DEVECO/jbr/bin/java.exe"
P12="$L/OpenHarmony.p12"; PW=123456
OUT="$HERE/../files"
WORK="${WORK:-$(mktemp -d)}"
export DEVECO_SDK_HOME="$DEVECO/sdk" PATH="$DEVECO/tools/node:$PATH"
sign() { "$J" -jar "$L/hap-sign-tool.jar" "$@"; }

# The app release cert, issued by "OpenHarmony Application CA" (the SDK ships the key, not this cert).
python3 - "$L/OpenHarmonyProfileRelease.pem" "$WORK" <<'EOF'
import re, sys
c = re.findall(r'-----BEGIN CERTIFICATE-----.*?-----END CERTIFICATE-----\n?', open(sys.argv[1]).read(), re.S)
open(sys.argv[2] + '/rootca.cer', 'w', newline='\n').write(c[0])
open(sys.argv[2] + '/subca.cer', 'w', newline='\n').write(c[1])
EOF
sign generate-app-cert -keyAlias "openharmony application release" -keyPwd $PW \
    -issuer "C=CN,O=OpenHarmony,OU=OpenHarmony Team,CN=OpenHarmony Application CA" \
    -issuerKeyAlias "openharmony application ca" -issuerKeyPwd $PW \
    -subject "C=CN,O=OpenHarmony,OU=OpenHarmony Team,CN=OpenHarmony Application Release" \
    -validity 3650 -signAlg SHA256withECDSA -keystoreFile "$P12" -keystorePwd $PW -outForm certChain \
    -rootCaCertFile "$WORK/rootca.cer" -subCaCertFile "$WORK/subca.cer" -outFile "$WORK/app-release.cer"

for pair in AnbridgeHost:com.hmos.anbridge.host AnbridgeLauncher:com.zhuoyi.appstore.lite; do
    p=${pair%%:*}; bundle=${pair#*:}
    rm -rf "$WORK/$p"; cp -r "$HERE/$p" "$WORK/$p"; rm -rf "$WORK/$p/entry/build" "$WORK/$p/.hvigor"
    (cd "$WORK/$p" && node "$DEVECO/tools/hvigor/bin/hvigorw.js" --mode module -p module=entry@default \
        -p product=default -p buildMode=release assembleHap --no-daemon)
    python3 - "$L/UnsgnedReleasedProfileTemplate.json" "$WORK/app-release.cer" "$bundle" "$WORK/$p-profile.json" <<'EOF'
import json, re, sys, time, uuid
tpl, cert, bundle, out = sys.argv[1:5]
d = json.load(open(tpl))
leaf = re.findall(r'-----BEGIN CERTIFICATE-----.*?-----END CERTIFICATE-----', open(cert).read(), re.S)[0] + '\n'
d['bundle-info'].update({'bundle-name': bundle, 'apl': 'system_basic', 'app-feature': 'hos_system_app',
                         'distribution-certificate': leaf, 'developer-id': 'OpenHarmony'})
d['uuid'] = str(uuid.uuid5(uuid.NAMESPACE_DNS, bundle + '.hmos2sweet'))
now = int(time.time())
d['validity'] = {'not-before': now - 86400, 'not-after': now + 10 * 365 * 86400}
json.dump(d, open(out, 'w', newline='\n'), indent=2)
EOF
    sign sign-profile -mode localSign -keyAlias "openharmony application profile release" -keyPwd $PW \
        -profileCertFile "$L/OpenHarmonyProfileRelease.pem" -inFile "$WORK/$p-profile.json" \
        -signAlg SHA256withECDSA -keystoreFile "$P12" -keystorePwd $PW -outFile "$WORK/$p.p7b"
    sign sign-app -mode localSign -keyAlias "openharmony application release" -keyPwd $PW \
        -appCertFile "$WORK/app-release.cer" -profileFile "$WORK/$p.p7b" \
        -inFile "$WORK/$p/entry/build/default/outputs/default/entry-default-unsigned.hap" \
        -signAlg SHA256withECDSA -keystoreFile "$P12" -keystorePwd $PW \
        -outFile "$OUT/$p.hap" -compatibleVersion 12 -signCode 1
    sign verify-app -inFile "$OUT/$p.hap" -outCertChain "$WORK/$p.chain.cer" -outProfile "$WORK/$p.vprofile.p7b"
done
echo "signed: $OUT/AnbridgeHost.hap $OUT/AnbridgeLauncher.hap"
