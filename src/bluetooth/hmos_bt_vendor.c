/*
 * libbt_vendor.z.so for HarmonyOS on Qualcomm Bluetooth controllers over a UART, from hmos2sweet.
 *
 * Galaxy S24 Ultra (hmos2galaxys24u): a WCN785x ("hamilton", FastConnect 7800) behind the same btpower
 * driver. In a OneOS session One UI's Bluetooth HAL (vendor.bluetooth-1-1-qti) is idle: its only client,
 * the Bluetooth app, is gone with zygote, so the UART is free. /vendor/etc/hmos/bt.conf (written by the
 * 35-bluetooth patch) names the UART and the firmware: hmtbtfw<ver>.tlv and hmtnv<ver>.bin, which
 * hmos-host makes visible from the phone's /vendor (bt_firmware, firmware). Without bt.conf the values
 * below are sweet's. What follows describes the sweet build.
 *
 * The OpenHarmony Bluetooth HCI service loads this library and asks it to
 * power the controller on and hand over an H4 UART file descriptor. sweet has
 * a Qualcomm WCN3990 ("cherokee") on /dev/ttyHS0, powered through the
 * downstream btpower driver. Before it can be used the controller needs its
 * ROM patch (crbtfw<ver>.tlv) and NVM (crnv<ver>.bin) from the "bluetooth"
 * partition (mounted at /vendor/bt_firmware by sweet-rproc).
 *
 * The whole setup (power, version query, 3 Mbaud switch, patch and NVM
 * download, HCI reset) runs synchronously when the HCI channel is opened; the
 * host only starts reading the UART afterwards. Protocol as in Linux
 * drivers/bluetooth/btqca.c + hci_qca.c.
 */
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------ OHOS ABI */
typedef enum { HCI_CMD, HCI_EVT, HCI_ACL_OUT, HCI_ACL_IN, HCI_MAX_CHANNEL } hci_channels_t;
typedef enum { BTC_OP_RESULT_SUCCESS, BTC_OP_RESULT_FAIL } BtOpResultT;
typedef enum {
    BT_OP_POWER_ON, BT_OP_POWER_OFF, BT_OP_HCI_CHANNEL_OPEN, BT_OP_HCI_CHANNEL_CLOSE, BT_OP_INIT,
    BT_OP_GET_LPM_TIMER, BT_OP_LPM_ENABLE, BT_OP_LPM_DISABLE, BT_OP_WAKEUP_LOCK, BT_OP_WAKEUP_UNLOCK,
    BT_OP_EVENT_CALLBACK
} BtOpcodeT;
typedef void (*InitCallback)(BtOpResultT result);
typedef struct {
    size_t size;
    InitCallback initCb;
    void *(*alloc)(int size);
    void (*dealloc)(void *buf);
    size_t (*xmitCb)(uint16_t opcode, void *pBuf);
} BtVendorCallbacksT;
typedef struct {
    size_t size;
    int (*init)(const BtVendorCallbacksT *pCb, unsigned char *localBdaddr);
    int (*op)(BtOpcodeT opcode, void *param);
    void (*close)(void);
} BtVendorInterfaceT;

/* ----------------------------------------------------------- hardware */
static char UART_DEV[64] = "/dev/ttyHS0";
static char FW_BT[16] = "crbtfw", FW_NV[16] = "crnv";
static int g_conf_loaded;

/* key=value lines: uart=, fw_bt=, fw_nv= */
static void load_conf(void)
{
    if (g_conf_loaded)
        return;
    g_conf_loaded = 1;
    FILE *f = fopen("/vendor/etc/hmos/bt.conf", "re");
    char line[128];
    if (!f)
        return;
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncmp(line, "uart=", 5))
            snprintf(UART_DEV, sizeof(UART_DEV), "%s", line + 5);
        else if (!strncmp(line, "fw_bt=", 6))
            snprintf(FW_BT, sizeof(FW_BT), "%s", line + 6);
        else if (!strncmp(line, "fw_nv=", 6))
            snprintf(FW_NV, sizeof(FW_NV), "%s", line + 6);
    }
    fclose(f);
}
#define BTPOWER_DEV "/dev/btpower"
#define BT_CMD_PWR_CTRL 0xbfad
#define TIOCPMGET 0x544D
#define TIOCPMPUT 0x544E
static const char *FW_DIRS[] = {"/vendor/bt_firmware/image", "/vendor/bt_firmware", "/vendor/firmware_mnt/image",
    "/vendor/firmware_phone", "/vendor/firmware", NULL};

#define EDL_PATCH_CMD_OPCODE 0xFC00
#define EDL_SET_BAUDRATE_CMD_OPCODE 0xFC48
#define EDL_WRITE_BD_ADDR_OPCODE 0xFC14
#define EDL_PATCH_VER_REQ_CMD 0x19
#define EDL_GET_BID_REQ_CMD 0x23
#define QCA_DISABLE_LOGGING 0xFC17
#define QCA_DISABLE_LOGGING_SUB_OP 0x14
#define TLV_TYPE_NVM 2
#define EDL_TAG_ID_HCI 17
#define EDL_PATCH_TLV_REQ_CMD 0x1E
#define EDL_CMD_REQ_RES_EVT 0x00
#define EDL_TVL_DNLD_RES_EVT 0x04
#define QCA_BAUDRATE_3000000 0x0E
#define MAX_SEGMENT 243
#define HCI_RESET 0x0C03

static const BtVendorCallbacksT *g_cb;
static unsigned char g_bdaddr[6];
static int g_uart = -1;
static int g_power = -1;

/* --------------------------------------------------------------- log */
typedef int (*LogFn)(int, int, unsigned int, const char *, const char *, ...);
static void LOG(const char *fmt, ...)
{
    static LogFn fn = (LogFn)-1;
    char buf[300];
    va_list ap;
    if (fn == (LogFn)-1) {
        void *h = dlopen("libhilog.so", RTLD_NOW);
        fn = h ? (LogFn)dlsym(h, "HiLogPrint") : NULL;
    }
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (fn)
        fn(3, 4, 0xD000105, "HMOS_BT", "%{public}s", buf);
    int k = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (k >= 0) {
        char line[340];
        int n = snprintf(line, sizeof(line), "<6>hmos-bt: %s\n", buf);
        if (write(k, line, n) < 0) {
        }
        close(k);
    }
}

/* -------------------------------------------------------------- UART */
static speed_t baud_const(int baud)
{
    switch (baud) {
        case 2400: return B2400;
        case 115200: return B115200;
        case 3000000: return B3000000;
        default: return B115200;
    }
}

static int uart_config(int fd, int baud, int flow)
{
    struct termios t;
    if (tcgetattr(fd, &t) < 0)
        return -1;
    cfmakeraw(&t);
    t.c_cflag |= CLOCAL | CREAD;
    if (flow)
        t.c_cflag |= CRTSCTS;
    else
        t.c_cflag &= ~CRTSCTS;
    cfsetospeed(&t, baud_const(baud));
    cfsetispeed(&t, baud_const(baud));
    if (tcsetattr(fd, TCSANOW, &t) < 0)
        return -1;
    tcflush(fd, TCIOFLUSH);
    return 0;
}

static int write_all(int fd, const uint8_t *p, size_t n)
{
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR || errno == EAGAIN)
                continue;
            return -1;
        }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static int read_exact(int fd, uint8_t *p, size_t n, int timeout_ms)
{
    while (n) {
        struct pollfd pf = {fd, POLLIN, 0};
        int r = poll(&pf, 1, timeout_ms);
        if (r <= 0)
            return -1;
        ssize_t got = read(fd, p, n);
        if (got <= 0) {
            if (got < 0 && (errno == EINTR || errno == EAGAIN))
                continue;
            return -1;
        }
        p += got;
        n -= (size_t)got;
    }
    return 0;
}

/* Qualcomm in-band sleep (IBS) bytes, between packets on the UART */
#define IBS_WAKE_IND 0xFD
#define IBS_WAKE_ACK 0xFC
#define IBS_SLEEP_IND 0xFE
static volatile int g_asleep; /* the controller said IBS_SLEEP_IND last */

/* the controller said it sleeps: WAKE_IND until it answers WAKE_ACK (setup only: the relay does it later) */
static void ibs_wake(int fd)
{
    for (int i = 0; i < 5 && g_asleep; i++) {
        uint8_t w = IBS_WAKE_IND, c;
        write_all(fd, &w, 1);
        while (read_exact(fd, &c, 1, 50) == 0) {
            if (c == IBS_WAKE_ACK || c == IBS_WAKE_IND) {
                g_asleep = 0;
                break;
            }
        }
    }
    if (g_asleep) {
        LOG("controller asleep: no WAKE_ACK");
        g_asleep = 0;
    }
}

static int send_cmd(int fd, uint16_t opcode, const uint8_t *param, uint8_t plen)
{
    uint8_t buf[4 + 255];
    if (g_asleep)
        ibs_wake(fd);
    buf[0] = 0x01; /* H4 command */
    buf[1] = opcode & 0xff;
    buf[2] = opcode >> 8;
    buf[3] = plen;
    if (plen)
        memcpy(buf + 4, param, plen);
    return write_all(fd, buf, 4 + (size_t)plen);
}

/* read one H4 event; returns the event code, payload in out (len in *len) */
static int read_event(int fd, uint8_t *out, int *len, int timeout_ms)
{
    uint8_t h[3];
    for (;;) {
        if (read_exact(fd, h, 1, timeout_ms) < 0)
            return -1;
        if (h[0] == 0x04)
            break; /* skip anything that is not an event packet */
        if (h[0] == IBS_SLEEP_IND) {
            g_asleep = 1;
        } else if (h[0] == IBS_WAKE_IND) {
            uint8_t ack = IBS_WAKE_ACK;
            write_all(fd, &ack, 1);
            g_asleep = 0;
        } else if (h[0] == IBS_WAKE_ACK) {
            g_asleep = 0;
        }
    }
    if (read_exact(fd, h + 1, 2, timeout_ms) < 0)
        return -1;
    if (read_exact(fd, out, h[2], timeout_ms) < 0)
        return -1;
    *len = h[2];
    return h[1];
}

/* wait for the vendor (0xFF) and/or command-complete events of an EDL command */
static int wait_edl(int fd, int want_vse, int want_cc, uint8_t *vse, int *vse_len, int timeout_ms)
{
    uint8_t ev[260];
    int len;
    while (want_vse || want_cc) {
        int code = read_event(fd, ev, &len, timeout_ms);
        if (code < 0)
            return -1;
        if (code == 0xFF && want_vse) {
            if (vse) {
                memcpy(vse, ev, (size_t)len);
                *vse_len = len;
            }
            want_vse = 0;
        } else if (code == 0x0E && want_cc) {
            want_cc = 0;
        }
    }
    return 0;
}

/* ----------------------------------------------------- QCA sequence */
static int qca_read_version(int fd, uint32_t *soc_id, uint16_t *rom_ver, int timeout_ms)
{
    uint8_t cmd = EDL_PATCH_VER_REQ_CMD;
    uint8_t ev[260];
    int len;
    if (send_cmd(fd, EDL_PATCH_CMD_OPCODE, &cmd, 1) < 0)
        return -1;
    for (int tries = 0; tries < 4; tries++) {
        int code = read_event(fd, ev, &len, timeout_ms);
        if (code < 0)
            return -1;
        uint8_t *d = NULL;
        if (code == 0xFF && len >= 2 + 12 && ev[0] == EDL_CMD_REQ_RES_EVT && (ev[1] == 0x02 || ev[1] == EDL_PATCH_VER_REQ_CMD)) {
            d = ev + 2; /* WCN3990: vendor event */
        } else if (code == 0x0E && len >= 4 + 2 + 12 && ev[1] == 0x00 && ev[2] == 0xFC) {
            d = ev + 4 + 2; /* WCN3991+: command complete, status, cresp, rtype */
        }
        if (d) {
            *soc_id = d[8] | d[9] << 8 | d[10] << 16 | (uint32_t)d[11] << 24;
            *rom_ver = (uint16_t)(d[6] | d[7] << 8);
            LOG("SoC version: product 0x%02x%02x%02x%02x patch 0x%02x%02x rom 0x%04x soc 0x%08x",
                d[3], d[2], d[1], d[0], d[5], d[4], *rom_ver, *soc_id);
            return 0;
        }
    }
    return -1;
}

static int qca_set_baud(int fd)
{
    uint8_t b = QCA_BAUDRATE_3000000;
    uart_config(fd, 115200, 0);
    if (send_cmd(fd, EDL_SET_BAUDRATE_CMD_OPCODE, &b, 1) < 0)
        return -1;
    tcdrain(fd);
    usleep(10000);
    uart_config(fd, 3000000, 1);
    /* the controller answers at the new speed; the event may be lost */
    uint8_t ev[260];
    int len;
    read_event(fd, ev, &len, 300);
    return 0;
}

static uint8_t *load_file(const char *name, size_t *size, char *found, size_t found_len)
{
    for (int i = 0; FW_DIRS[i]; i++) {
        char path[256];
        snprintf(path, sizeof(path), "%s/%s", FW_DIRS[i], name);
        FILE *f = fopen(path, "rb");
        if (!f)
            continue;
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        uint8_t *buf = n > 0 ? malloc((size_t)n) : NULL;
        if (buf && fread(buf, 1, (size_t)n, f) == (size_t)n) {
            fclose(f);
            *size = (size_t)n;
            snprintf(found, found_len, "%s", path);
            return buf;
        }
        free(buf);
        fclose(f);
    }
    return NULL;
}

/*
 * NVM tags as btqca's qca_tlv_check_data: the HCI transport tag (17) carries the UART speed the controller
 * uses after its reset and the in-band sleep bit. HarmonyOS' H4 host does not do in-band sleep, so the bit
 * is cleared; the speed is the one set with EDL_SET_BAUDRATE.
 */
/* the phone's own address, copied by hmos-host from One UI (/mnt/vendor/efs/bluetooth/bt_addr) */
static void load_bdaddr(void)
{
    FILE *f = fopen("/dev/hmos/bt_addr", "re");
    if (!f)
        return;
    unsigned a[6];
    if (fscanf(f, "%2x:%2x:%2x:%2x:%2x:%2x", &a[0], &a[1], &a[2], &a[3], &a[4], &a[5]) == 6) {
        for (int i = 0; i < 6; i++)
            g_bdaddr[i] = (unsigned char)a[i];
        LOG("address from One UI: %02x:%02x:**:**:**:%02x", a[0], a[1], a[5]);
    }
    fclose(f);
}

static int have_bdaddr(void)
{
    for (int i = 0; i < 6; i++)
        if (g_bdaddr[i])
            return 1;
    return 0;
}

static void nvm_fixup(uint8_t *fw, size_t size)
{
    if (size < 4 || fw[0] != TLV_TYPE_NVM)
        return;
    size_t length = (size_t)fw[1] | (size_t)fw[2] << 8 | (size_t)fw[3] << 16;
    uint8_t *data = fw + 4;
    if (length > size - 4)
        length = size - 4;
    size_t idx = 0;
    while (idx + 12 <= length) {
        uint8_t *t = data + idx;
        unsigned tag = t[0] | t[1] << 8, tlen = t[2] | t[3] << 8;
        if (idx + 12 + tlen > length)
            break;
        if (tag == 2 && tlen == 6 && have_bdaddr()) {
            /* BD address tag, applied again at every HCI reset: bdaddr_t order (reversed) */
            for (int i = 0; i < 6; i++)
                t[12 + i] = g_bdaddr[5 - i];
        }
        if (tag == EDL_TAG_ID_HCI && tlen >= 3) {
            uint8_t before0 = t[12], before1 = t[13];
            t[12] &= (uint8_t)~0x80;
            t[13] = QCA_BAUDRATE_3000000;
            LOG("NVM tag 17: transport 0x%02x -> 0x%02x, baud 0x%02x -> 0x%02x", before0, t[12], before1, t[13]);
        }
        /* tag 27 (deep sleep) stays as the file has it: cleared, the controller stopped answering after the
         * download (stage-v13); asleep, the relay wakes it */
        idx += 12 + tlen;
    }
}

static int qca_download(int fd, const char *name, int is_patch, int *mode_io)
{
    size_t size = 0;
    char path[256];
    uint8_t *fw = load_file(name, &size, path, sizeof(path));
    if (!fw) {
        LOG("%s not found", name);
        for (int i = 0; FW_DIRS[i]; i++) {
            DIR *d = opendir(FW_DIRS[i]);
            if (!d) {
                LOG("  %s: cannot open (errno %d)", FW_DIRS[i], errno);
                continue;
            }
            char line[300];
            size_t n = 0;
            struct dirent *de;
            line[0] = 0;
            while ((de = readdir(d)) != NULL && n < sizeof(line) - 40) {
                if (de->d_name[0] != '.')
                    n += snprintf(line + n, sizeof(line) - n, "%s ", de->d_name);
            }
            closedir(d);
            LOG("  %s: %s", FW_DIRS[i], line);
        }
        return -1;
    }
    /* TLV: type/length word, then for a patch total_size, data_length,
     * format_version, signature, download_mode (offset 14) which tells
     * whether the controller answers each segment with a vendor event */
    int mode = *mode_io;
    if (is_patch && size > 16)
        mode = *mode_io = fw[14];
    if (!is_patch)
        nvm_fixup(fw, size);
    int want_vse = !(mode == 1 || mode == 3);
    int want_cc = 0;
    LOG("downloading %s (%zu bytes, mode %d)", path, size, mode);
    size_t off = 0;
    int seg = 0;
    while (off < size) {
        uint8_t p[2 + MAX_SEGMENT];
        size_t n = size - off < MAX_SEGMENT ? size - off : MAX_SEGMENT;
        p[0] = EDL_PATCH_TLV_REQ_CMD;
        p[1] = (uint8_t)n;
        memcpy(p + 2, fw + off, n);
        if (send_cmd(fd, EDL_PATCH_CMD_OPCODE, p, (uint8_t)(n + 2)) < 0) {
            free(fw);
            return -1;
        }
        off += n;
        int last = off >= size;
        if (wait_edl(fd, want_vse, want_cc, NULL, NULL, last ? 300 : 2000) < 0 && !last) {
            LOG("%s: no answer to segment %d", name, seg);
            free(fw);
            return -1;
        }
        seg++;
    }
    free(fw);
    LOG("%s: %d segments sent", name, seg);
    return 0;
}

/* board id (WCN7850, QCA2066): the NVM is hmtnv<rom>.b<bid> */
static int qca_read_bid(int fd, unsigned *bid)
{
    uint8_t cmd = EDL_GET_BID_REQ_CMD;
    uint8_t ev[260];
    int len;
    if (send_cmd(fd, EDL_PATCH_CMD_OPCODE, &cmd, 1) < 0)
        return -1;
    for (int tries = 0; tries < 6; tries++) {
        int code = read_event(fd, ev, &len, 1000);
        if (code < 0)
            return -1;
        /* command complete: ncmd, opcode, then cresp, rtype, length, board id (Linux btqca reads it without
         * the status byte that the version answer has); both layouts are accepted */
        if (code == 0x0E && len >= 3 + 5 && ev[1] == 0x00 && ev[2] == 0xFC && ev[3] == EDL_CMD_REQ_RES_EVT &&
            ev[4] == EDL_GET_BID_REQ_CMD) {
            *bid = (unsigned)ev[6] << 8 | ev[7];
            return 0;
        }
        if (code == 0x0E && len >= 4 + 5 && ev[1] == 0x00 && ev[2] == 0xFC && ev[4] == EDL_CMD_REQ_RES_EVT &&
            ev[5] == EDL_GET_BID_REQ_CMD) {
            *bid = (unsigned)ev[7] << 8 | ev[8];
            return 0;
        }
        if (code == 0x0E && len >= 3) {
            LOG("board id: unexpected answer (%d bytes: %02x %02x %02x %02x %02x %02x)", len, ev[0], ev[1], ev[2],
                len > 3 ? ev[3] : 0, len > 4 ? ev[4] : 0, len > 5 ? ev[5] : 0);
        }
        if (code == 0xFF && len >= 2 + 3 && ev[0] == EDL_CMD_REQ_RES_EVT && ev[1] == EDL_GET_BID_REQ_CMD) {
            *bid = (unsigned)ev[3] << 8 | ev[4];
            return 0;
        }
    }
    return -1;
}

static void qca_disable_logging(int fd)
{
    uint8_t p[2] = {QCA_DISABLE_LOGGING_SUB_OP, 0x00};
    if (send_cmd(fd, QCA_DISABLE_LOGGING, p, 2) == 0)
        wait_edl(fd, 0, 1, NULL, NULL, 1000);
}

/* the command completes of the download (one per segment in modes 1 and 3) are not read one by one: drop
 * whatever is queued, or the stack takes them for answers to its own commands (stage-v12: 312 bytes of them
 * were still there after setup, and our own HCI reset "succeeded" on one) */
static void drain(int fd)
{
    uint8_t ev[260];
    int len, n = 0;
    while (read_event(fd, ev, &len, 100) >= 0)
        n++;
    if (n)
        LOG("%d stale events dropped", n);
}

static int hci_reset(int fd)
{
    uint8_t ev[260];
    int len;
    drain(fd);
    if (send_cmd(fd, HCI_RESET, NULL, 0) < 0)
        return -1;
    for (int i = 0; i < 8; i++) {
        int code = read_event(fd, ev, &len, 2000);
        if (code < 0) {
            LOG("HCI reset: no answer (asleep %d)", g_asleep);
            return -1;
        }
        if (code == 0x0E && len >= 4 && ev[1] == (HCI_RESET & 0xff) && ev[2] == (HCI_RESET >> 8)) {
            if (ev[3] != 0)
                LOG("HCI reset: status 0x%02x", ev[3]);
            return ev[3] == 0 ? 0 : -1;
        }
        LOG("HCI reset: event 0x%02x (%d bytes: %02x %02x %02x %02x) skipped", code, len, ev[0], ev[1], ev[2],
            len > 3 ? ev[3] : 0);
    }
    return -1;
}

static void set_bdaddr(int fd)
{
    int zero = 1;
    for (int i = 0; i < 6; i++)
        if (g_bdaddr[i])
            zero = 0;
    if (zero)
        return;
    uint8_t p[6];
    for (int i = 0; i < 6; i++)
        p[i] = g_bdaddr[5 - i];
    send_cmd(fd, EDL_WRITE_BD_ADDR_OPCODE, p, 6);
    wait_edl(fd, 1, 1, NULL, NULL, 500);
}

static int controller_setup(int fd)
{
    load_conf();
    load_bdaddr();
    uint32_t soc_id = 0;
    uint16_t rom = 0;
    ioctl(fd, TIOCPMGET, 0);
    uart_config(fd, 115200, 1);
    usleep(100000);
    /* the stack gives the whole setup about 4.5 s (startup_timer_expired): the S24 Ultra's chip only answers
     * after the pulses, so the first try is short */
    if (qca_read_version(fd, &soc_id, &rom, 250) < 0) {
        /* WCN399x boot pulse: 0xC0 (off) at 2400 baud, 0xFC (on) at 115200 */
        LOG("no answer, sending the WCN399x power pulses");
        uint8_t off = 0xC0, on = 0xFC;
        uart_config(fd, 2400, 0);
        write_all(fd, &off, 1);
        tcdrain(fd);
        usleep(5000);
        uart_config(fd, 115200, 0);
        write_all(fd, &on, 1);
        tcdrain(fd);
        usleep(100000);
        uart_config(fd, 115200, 1);
        if (qca_read_version(fd, &soc_id, &rom, 1000) < 0) {
            LOG("controller does not answer on %s", UART_DEV);
            return -1;
        }
    }
    qca_set_baud(fd);
    unsigned v = ((rom & 0x0f00) >> 4) | (rom & 0x000f);
    char name[32];
    char fallback[32];
    snprintf(name, sizeof(name), "%s%02x.tlv", FW_BT, v);
    snprintf(fallback, sizeof(fallback), "%s%s.tlv", FW_BT, strcmp(FW_BT, "crbtfw") ? "20" : "21");
    int mode = 0;
    if (qca_download(fd, name, 1, &mode) < 0 && qca_download(fd, fallback, 1, &mode) < 0)
        return -1;
    usleep(10000);
    /* WCN7850 (hmt*): the NVM goes with the board id, hmtnv<rom>.b<bid> (btqca.c), .bin without one */
    unsigned bid = 0;
    char byboard[32] = "";
    if (strcmp(FW_NV, "crnv") && qca_read_bid(fd, &bid) == 0) {
        LOG("board id 0x%04x", bid);
        if (bid != 0 && bid != 0xffff)
            snprintf(byboard, sizeof(byboard), "%s%02x.b%02x", FW_NV, v, bid);
    }
    snprintf(name, sizeof(name), "%s%02x.bin", FW_NV, v);
    snprintf(fallback, sizeof(fallback), "%s%s.bin", FW_NV, strcmp(FW_NV, "crnv") ? "20" : "21");
    if ((!*byboard || qca_download(fd, byboard, 0, &mode) < 0) && qca_download(fd, name, 0, &mode) < 0 &&
        qca_download(fd, fallback, 0, &mode) < 0) {
        /* the phone ships only board files (hmtnv20.b20, .b39, .b3c on the S24 Ultra) and no .bin: without
         * the board id the first of them is better than no NVM at all (no NVM: HCI init fails and HarmonyOS'
         * Bluetooth service gives up and turns Bluetooth off again) */
        char pat[32], any[32] = "";
        snprintf(pat, sizeof(pat), "%s%02x.b", FW_NV, v);
        for (int i = 0; FW_DIRS[i] && !*any; i++) {
            DIR *d = opendir(FW_DIRS[i]);
            if (!d)
                continue;
            struct dirent *e;
            while ((e = readdir(d)))
                if (!strncmp(e->d_name, pat, strlen(pat)) && (!*any || strcmp(e->d_name, any) < 0))
                    snprintf(any, sizeof(any), "%s", e->d_name);
            closedir(d);
        }
        if (!*any)
            return -1;
        LOG("no NVM for this board: using %s", any);
        if (qca_download(fd, any, 0, &mode) < 0)
            return -1;
    }
    usleep(50000);
    if (strcmp(FW_NV, "crnv"))
        qca_disable_logging(fd);
    if (hci_reset(fd) < 0) {
        LOG("HCI reset failed");
        return -1;
    }
    set_bdaddr(fd);
    LOG("controller ready at 3 Mbaud");
    return 0;
}

/* ------------------------------------------------------------ relay */
/*
 * The controller keeps Qualcomm's in-band sleep on whatever the NVM says (stage-v12, 2026-12-05: after the
 * first answer it sent IBS_SLEEP_IND, and every command after a second of silence went unanswered: the stack's
 * HCI reset timed out and Bluetooth turned itself off). HarmonyOS' HCI layer writes plain H4, so the stack gets
 * one end of a socket pair and this thread carries the bytes: it wakes the controller (WAKE_IND, wait for
 * WAKE_ACK) before it sends, acknowledges the controller's WAKE_IND, and keeps the IBS bytes away from the stack.
 */
static int g_sock[2] = {-1, -1};
static pthread_t g_relay;
static volatile int g_relay_run;

struct h4rx { int need, got, type; uint8_t hdr[4]; };

/* bytes from the UART: IBS bytes between packets are consumed, the rest goes to the stack as it is */
static void relay_rx(struct h4rx *st, const uint8_t *b, ssize_t n, int sock, int uart)
{
    uint8_t out[1024];
    int o = 0;
    for (ssize_t i = 0; i < n; i++) {
        uint8_t c = b[i];
        if (st->type == 0) {
            if (c == IBS_SLEEP_IND) { g_asleep = 1; continue; }
            if (c == IBS_WAKE_ACK) { g_asleep = 0; continue; }
            if (c == IBS_WAKE_IND) {
                uint8_t ack = IBS_WAKE_ACK;
                write_all(uart, &ack, 1);
                g_asleep = 0;
                continue;
            }
            st->need = c == 0x04 ? 2 : c == 0x03 ? 3 : (c == 0x02 || c == 0x05) ? 4 : 0;
            if (st->need == 0) {
                LOG("relay: byte 0x%02x between packets dropped", c);
                continue;
            }
            st->type = c;
            st->got = 0;
            out[o++] = c;
        } else {
            out[o++] = c;
            if (st->need > 0 && st->got < st->need && st->got < 4) {
                st->hdr[st->got++] = c;
                if (st->got == st->need) {
                    int plen = st->type == 0x04 ? st->hdr[1]
                             : st->type == 0x03 ? st->hdr[2]
                             : st->type == 0x02 ? (st->hdr[2] | st->hdr[3] << 8)
                             : ((st->hdr[2] | st->hdr[3] << 8) & 0x3fff);
                    st->need = -plen; /* payload left, negative */
                    if (plen == 0)
                        st->type = 0;
                }
            } else if (st->need < 0) {
                if (++st->need == 0)
                    st->type = 0;
            }
        }
        if (o == (int)sizeof(out)) {
            write_all(sock, out, (size_t)o);
            o = 0;
        }
    }
    if (o)
        write_all(sock, out, (size_t)o);
}

static void *relay_main(void *arg)
{
    (void)arg;
    int uart = g_uart, sock = g_sock[1];
    struct h4rx st = {0, 0, 0, {0}};
    uint8_t pend[2048];
    ssize_t npend = 0;
    int waking = 0, tries = 0;
    struct timespec t0 = {0, 0};
    while (g_relay_run) {
        struct pollfd pf[2] = {{uart, POLLIN, 0}, {sock, npend ? 0 : POLLIN, 0}};
        int r = poll(pf, 2, waking ? 20 : 200);
        if (r < 0 && errno != EINTR)
            break;
        if (pf[0].revents & POLLIN) {
            uint8_t b[1024];
            ssize_t n = read(uart, b, sizeof(b));
            if (n > 0)
                relay_rx(&st, b, n, sock, uart);
        }
        if (pf[1].revents & (POLLHUP | POLLERR))
            break;
        if (!npend && (pf[1].revents & POLLIN)) {
            npend = read(sock, pend, sizeof(pend));
            if (npend <= 0)
                break;
        }
        if (npend) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            long ms = (now.tv_sec - t0.tv_sec) * 1000 + (now.tv_nsec - t0.tv_nsec) / 1000000;
            if (g_asleep && (!waking || ms > 100)) {
                if (waking && ++tries > 5) {
                    LOG("relay: no WAKE_ACK after %d tries, sending anyway", tries);
                    g_asleep = 0;
                } else {
                    uint8_t w = IBS_WAKE_IND;
                    write_all(uart, &w, 1);
                    waking = 1;
                    t0 = now;
                    continue;
                }
            }
            if (!g_asleep) {
                write_all(uart, pend, (size_t)npend);
                npend = 0;
                waking = 0;
                tries = 0;
            }
        }
    }
    LOG("relay stopped");
    return NULL;
}

static int relay_start(void)
{
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, g_sock) < 0) {
        LOG("socketpair: %s", strerror(errno));
        return -1;
    }
    g_relay_run = 1;
    if (pthread_create(&g_relay, NULL, relay_main, NULL) != 0) {
        close(g_sock[0]);
        close(g_sock[1]);
        g_sock[0] = g_sock[1] = -1;
        return -1;
    }
    return 0;
}

static void relay_stop(void)
{
    if (g_sock[0] < 0)
        return;
    g_relay_run = 0;
    shutdown(g_sock[0], SHUT_RDWR);
    pthread_join(g_relay, NULL);
    close(g_sock[0]);
    close(g_sock[1]);
    g_sock[0] = g_sock[1] = -1;
}

static int power(int on)
{
    if (g_power < 0)
        g_power = open(BTPOWER_DEV, O_RDWR | O_CLOEXEC);
    if (g_power < 0) {
        LOG("open %s: %s", BTPOWER_DEV, strerror(errno));
        return -1;
    }
    if (ioctl(g_power, BT_CMD_PWR_CTRL, (unsigned long)on) < 0) {
        LOG("power %d: %s", on, strerror(errno));
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------- interface */
static int vendor_init(const BtVendorCallbacksT *cb, unsigned char *addr)
{
    g_cb = cb;
    if (addr)
        memcpy(g_bdaddr, addr, 6);
    return 0;
}

static int vendor_op(BtOpcodeT opcode, void *param)
{
    switch (opcode) {
        case BT_OP_POWER_ON:
            power(0);
            usleep(20000);
            return power(1);
        case BT_OP_POWER_OFF:
            return power(0);
        case BT_OP_HCI_CHANNEL_OPEN: {
            int *fds = param;
            load_conf();
            g_uart = open(UART_DEV, O_RDWR | O_NOCTTY | O_CLOEXEC);
            if (g_uart < 0) {
                LOG("open %s: %s", UART_DEV, strerror(errno));
                return -1;
            }
            if (controller_setup(g_uart) < 0) {
                close(g_uart);
                g_uart = -1;
                return -1;
            }
            drain(g_uart);
            if (relay_start() < 0) {
                close(g_uart);
                g_uart = -1;
                return -1;
            }
            for (int i = 0; i < HCI_MAX_CHANNEL; i++)
                fds[i] = g_sock[0];
            return 1;
        }
        case BT_OP_HCI_CHANNEL_CLOSE:
            relay_stop();
            if (g_uart >= 0) {
                ioctl(g_uart, TIOCPMPUT, 0);
                close(g_uart);
                g_uart = -1;
            }
            return 0;
        case BT_OP_INIT:
            if (g_cb && g_cb->initCb)
                g_cb->initCb(BTC_OP_RESULT_SUCCESS);
            return 0;
        case BT_OP_GET_LPM_TIMER:
            if (param)
                *(uint32_t *)param = 3000;
            return 0;
        default:
            return 0;
    }
}

static void vendor_close(void)
{
    relay_stop();
    if (g_uart >= 0)
        close(g_uart);
    g_uart = -1;
    if (g_power >= 0) {
        ioctl(g_power, BT_CMD_PWR_CTRL, 0UL);
        close(g_power);
    }
    g_power = -1;
}

/* libhci_interface_service_1.0.z.so calls vendor_init/vendor_op through __cfi_slowpath@plt,
 * which looks up a page-aligned exported __cfi_check entry point in this DSO. */
__attribute__((visibility("default"), aligned(4096)))
void __cfi_check(uint64_t CallSiteTypeId, void *TargetAddr, void *DiagData)
{
    (void)CallSiteTypeId;
    (void)TargetAddr;
    (void)DiagData;
}

__attribute__((visibility("default"))) const BtVendorInterfaceT BLUETOOTH_VENDOR_LIB_INTERFACE = {
    sizeof(BtVendorInterfaceT), vendor_init, vendor_op, vendor_close,
};
