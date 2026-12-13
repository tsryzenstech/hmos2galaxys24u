"""The target: Samsung Galaxy S24 Ultra, SM-S928B (e3q), Snapdragon 8 Gen 3 (SM8650, "pineapple").

Facts the patches and hmos-host use. [F] read on a phone or in Samsung's sources, [I] inferred, not checked.
"""

MODEL = "SM-S928B"
MARKET_NAME = "Galaxy S24 Ultra"  # what Settings shows as the device name (const.product.name)
CODENAME = "e3q"                 # ohos.boot.hardware: picks fstab.e3q and init.e3q.usb.cfg
SOC = "SM8650"

# panel: Samsung S6E3HAF (E3_S6E3HAF_AMB679FN01), 6.8", 1440x3120 native, LTPO 1-120 Hz [F]
PANEL_W, PANEL_H, PANEL_HZ = 1440, 3120, 120
DPI = 600                        # 1440 / 3.75 = 384 vp wide, close to sweet's 375 [I]
# centred punch hole near the top edge, at the native resolution [I: from photos, not measured]
CUTOUT_AREA = "686 30 68 68"     # x y w h
CUTOUT_PATH = "M686 30 h68 v68 h-68 Z"

USB_CONTROLLER = "a600000.dwc3"  # SM8650 dwc3 [F, DT]
BT_UART = "/dev/ttyHS0"          # [I] WCN785x "hamilton" UART; set in patches/35-bluetooth if it differs
BT_FW = ("hmtbtfw", "hmtnv")     # WCN785x ROM patch / NVM prefixes (Linux btqca, QCA_WCN7850) [F]
VIB_INPUT = "sec_vibrator_inputff"  # Samsung's FF wrapper of the CS40L26 [F]

# Huawei's customisation layers. On a Huawei phone the bootloader passes the OEMINFO values on the command line;
# init's libhmos_cust_init turns "devmodel=" and "vendorcountry=" into const.cust.devmodel/vendor/region and
# const.cust.config_dir_layer (/system/etc/cust/baselayer.cfg). Without them only the base layers exist and
# themes and wallpapers (/sys_prod/variant/hw_oem/<devmodel>, /sys_prod/variant/region_comm/china through
# its parent_cust.cfg, /cust/hw/cn) are missing: only the default wallpaper. ALN-AL10P is the variant of the
# HarmonyOS 7 OTA (Mate 60 series) that carries the theme set.
CUST_DEVMODEL = "ALN-AL10P"
CUST_VENDORCOUNTRY = "hw/cn"

# guest command line (hmos_compat serves it as the guest's /proc/cmdline)
CMDLINE = ("hardware=%s ohos.boot.hardware=%s buildvariant=user ohos.boot.sn=HMOS%s devmodel=%s vendorcountry=%s "
           "certifiedModel=%s" % (CODENAME, CODENAME, CODENAME.upper(), CUST_DEVMODEL, CUST_VENDORCOUNTRY, MODEL))

# the guest's data image (ext4, sparse file in the stage's data folder)
DATA_SIZE_MB = 32768
