/*
 * pcm_bridge.h: the part of tinyalsa's API that hmos_audio_vdi.cpp uses, played through hmos-audio
 * (src/audio-bridge) instead of an ALSA card.
 *
 * On the Galaxy S24 Ultra the sound card belongs to One UI's audio HAL (AudioReach graphs set up by its
 * AGM service; a bare PCM node plays nothing), and One UI's audioserver keeps running in a OneOS session.
 * So the HarmonyOS audio VDI streams 16-bit PCM over /dev/hmos/audio.sock to hmos-audio, which runs on
 * One UI's side and plays it with AAudio. Built with -DHMOS_AUDIO_BRIDGE (build/build_ohos.sh); without it
 * the VDI uses tinyalsa as on sweet.
 *
 * Protocol (SOCK_STREAM, little endian), one stream per connection:
 *   -> open  {'HMAU', dir 0 out / 1 in, rate, channels, period_frames, periods, usage}
 *   <- reply {status (0 ok, else -errno), rate, channels, buffer_frames}
 *   -> {1 DATA, bytes} + bytes            output: frames to play (blocking: hmos-audio's write paces it)
 *   -> {2 READ, frames}                   input:  <- {1 DATA, bytes} + bytes
 *   -> {3 TIME, 0}                        <- {frames presented (u64), CLOCK_MONOTONIC ns (s64)}
 *
 * License: Apache-2.0
 */
#ifndef HMOS_PCM_BRIDGE_H
#define HMOS_PCM_BRIDGE_H
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#define HMOS_AUDIO_SOCKET "/dev/hmos/audio.sock"

enum pcm_format { PCM_FORMAT_S16_LE = 0, PCM_FORMAT_S32_LE, PCM_FORMAT_S8, PCM_FORMAT_S24_LE };
#define PCM_OUT 0x00000000
#define PCM_IN 0x10000000
#define PCM_MONOTONIC 0x00000008

struct pcm_config {
    unsigned int channels;
    unsigned int rate;
    unsigned int period_size;
    unsigned int period_count;
    enum pcm_format format;
    unsigned int start_threshold;
    unsigned int stop_threshold;
    unsigned int silence_threshold;
    unsigned int silence_size;
    int avail_min;
};

struct pcm {
    int fd = -1;
    bool in = false;
    unsigned int rate = 48000, channels = 2, buffer_frames = 0;
    uint64_t written = 0;
    char error[160] = {0};
};

namespace hmos_bridge {
inline bool full_io(int fd, void *buf, size_t len, bool rd)
{
    char *p = static_cast<char *>(buf);
    while (len > 0) {
        ssize_t n = rd ? recv(fd, p, len, 0) : send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        p += n;
        len -= size_t(n);
    }
    return true;
}
}

inline struct pcm *pcm_open(unsigned int, unsigned int, unsigned int flags, const struct pcm_config *cfg)
{
    auto *p = new pcm();
    p->in = (flags & PCM_IN) != 0;
    p->fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un a = {};
    a.sun_family = AF_UNIX;
    strncpy(a.sun_path, HMOS_AUDIO_SOCKET, sizeof(a.sun_path) - 1);
    if (p->fd < 0 || connect(p->fd, reinterpret_cast<struct sockaddr *>(&a), sizeof(a)) != 0) {
        snprintf(p->error, sizeof(p->error), "hmos-audio not reachable at %s: %s", HMOS_AUDIO_SOCKET,
            strerror(errno));
        return p;
    }
    uint32_t req[7] = { 0x55414d48 /* "HMAU" */, p->in ? 1u : 0u, cfg->rate, cfg->channels, cfg->period_size,
        cfg->period_count, 0 };
    int32_t rep[4];
    if (!hmos_bridge::full_io(p->fd, req, sizeof(req), false) || !hmos_bridge::full_io(p->fd, rep, sizeof(rep), true)
        || rep[0] != 0) {
        snprintf(p->error, sizeof(p->error), "hmos-audio refused the stream (%d)", rep[0]);
        close(p->fd);
        p->fd = -1;
        return p;
    }
    p->rate = uint32_t(rep[1]);
    p->channels = uint32_t(rep[2]);
    p->buffer_frames = uint32_t(rep[3]);
    return p;
}

inline int pcm_is_ready(struct pcm *p)
{
    return p != nullptr && p->fd >= 0;
}

inline const char *pcm_get_error(struct pcm *p)
{
    return p ? p->error : "no pcm";
}

inline int pcm_close(struct pcm *p)
{
    if (p != nullptr) {
        if (p->fd >= 0) {
            close(p->fd);
        }
        delete p;
    }
    return 0;
}

/* the AAudio stream runs from the open to the close: start/stop (pause/resume of the VDI) change nothing,
 * writes simply stop arriving while paused */
inline int pcm_start(struct pcm *p)
{
    return pcm_is_ready(p) ? 0 : -EBADF;
}

inline int pcm_stop(struct pcm *p)
{
    return pcm_is_ready(p) ? 0 : -EBADF;
}

inline unsigned int pcm_get_buffer_size(struct pcm *p)
{
    return p ? p->buffer_frames : 0;
}

inline int pcm_writei(struct pcm *p, const void *data, unsigned int frames)
{
    uint32_t bytes = frames * p->channels * 2;
    uint32_t hdr[2] = { 1, bytes };
    if (!hmos_bridge::full_io(p->fd, hdr, sizeof(hdr), false) ||
        !hmos_bridge::full_io(p->fd, const_cast<void *>(data), bytes, false)) {
        snprintf(p->error, sizeof(p->error), "hmos-audio: write failed: %s", strerror(errno));
        return -EIO;
    }
    p->written += frames;
    return int(frames);
}

inline int pcm_readi(struct pcm *p, void *data, unsigned int frames)
{
    uint32_t req[2] = { 2, frames };
    uint32_t hdr[2];
    uint32_t want = frames * p->channels * 2;
    if (!hmos_bridge::full_io(p->fd, req, sizeof(req), false) || !hmos_bridge::full_io(p->fd, hdr, sizeof(hdr), true) ||
        hdr[1] > want || !hmos_bridge::full_io(p->fd, data, hdr[1], true)) {
        snprintf(p->error, sizeof(p->error), "hmos-audio: read failed: %s", strerror(errno));
        return -EIO;
    }
    if (hdr[1] < want) {
        memset(static_cast<char *>(data) + hdr[1], 0, want - hdr[1]);
    }
    return int(frames);
}

/* tinyalsa's meaning: frames free in the buffer, and when the hardware pointer was where it is */
inline int pcm_get_htimestamp(struct pcm *p, unsigned int *avail, struct timespec *ts)
{
    uint32_t req[2] = { 3, 0 };
    struct {
        uint64_t frames;
        int64_t ns;
    } rep;
    if (!hmos_bridge::full_io(p->fd, req, sizeof(req), false) || !hmos_bridge::full_io(p->fd, &rep, sizeof(rep), true)) {
        return -1;
    }
    uint64_t buffered = p->written > rep.frames ? p->written - rep.frames : 0;
    *avail = buffered >= p->buffer_frames ? 0 : unsigned(p->buffer_frames - buffered);
    ts->tv_sec = time_t(rep.ns / 1000000000LL);
    ts->tv_nsec = long(rep.ns % 1000000000LL);
    return 0;
}

/* no mixer: routing and volume are One UI's audio HAL's. A mixer with no controls keeps the VDI's routing
 * code (sweet's mixer paths) a no-op. */
struct mixer { int unused; };
struct mixer_ctl { int unused; };
enum mixer_ctl_type { MIXER_CTL_TYPE_BOOL, MIXER_CTL_TYPE_INT, MIXER_CTL_TYPE_ENUM, MIXER_CTL_TYPE_BYTE,
    MIXER_CTL_TYPE_IEC958, MIXER_CTL_TYPE_INT64, MIXER_CTL_TYPE_UNKNOWN };

inline struct mixer *mixer_open(unsigned int)
{
    static struct mixer m;
    return &m;
}
inline void mixer_close(struct mixer *) {}
inline const char *mixer_get_name(struct mixer *)
{
    return "hmos-audio (AAudio on One UI)";
}
inline unsigned int mixer_get_num_ctls(struct mixer *)
{
    return 0;
}
inline struct mixer_ctl *mixer_get_ctl_by_name(struct mixer *, const char *)
{
    return nullptr;
}
inline enum mixer_ctl_type mixer_ctl_get_type(const struct mixer_ctl *)
{
    return MIXER_CTL_TYPE_UNKNOWN;
}
inline unsigned int mixer_ctl_get_num_values(const struct mixer_ctl *)
{
    return 0;
}
inline int mixer_ctl_get_value(const struct mixer_ctl *, unsigned int)
{
    return 0;
}
inline const char *mixer_ctl_get_enum_string(struct mixer_ctl *, unsigned int)
{
    return "";
}
inline int mixer_ctl_set_value(struct mixer_ctl *, unsigned int, int)
{
    return -EINVAL;
}
inline int mixer_ctl_set_enum_by_string(struct mixer_ctl *, const char *)
{
    return -EINVAL;
}
inline int mixer_ctl_set_array(struct mixer_ctl *, const void *, size_t)
{
    return -EINVAL;
}

/*
 * Call audio. A circuit switched call's audio never leaves the modem/ADSP: One UI's audio HAL starts the
 * VoiceMMode1 session when the audio mode becomes IN_CALL and its primary output is routed (what One UI's
 * telephony does through AudioManager.setMode). One UI's framework is stopped in a session, so the VDI asks
 * hmos-audio to do it through audioserver. One short control connection per change:
 *   -> open  {'HMAU', dir 2 (control), 0...}            <- reply {status, 0, 0, 0}
 *   -> {5 VOICE, 16} + {active, out pin, voice volume (float bits), mic mute}   <- {status}
 */
namespace hmos_bridge {
inline int voice(bool active, uint32_t pin, float volume, bool micMute)
{
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -errno;
    }
    struct sockaddr_un a = {};
    a.sun_family = AF_UNIX;
    strncpy(a.sun_path, HMOS_AUDIO_SOCKET, sizeof(a.sun_path) - 1);
    struct timeval tv = { 5, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    int ret = -EIO;
    uint32_t req[7] = { 0x55414d48, 2, 0, 0, 0, 0, 0 };
    int32_t rep[4] = { -EIO, 0, 0, 0 };
    uint32_t vbits;
    memcpy(&vbits, &volume, sizeof(vbits));
    uint32_t cmd[6] = { 5, 16, active ? 1u : 0u, pin, vbits, micMute ? 1u : 0u };
    int32_t st = -EIO;
    if (connect(fd, reinterpret_cast<struct sockaddr *>(&a), sizeof(a)) == 0 && full_io(fd, req, sizeof(req), false)
        && full_io(fd, rep, sizeof(rep), true) && rep[0] == 0 && full_io(fd, cmd, sizeof(cmd), false)
        && full_io(fd, &st, sizeof(st), true)) {
        ret = st;
    } else if (rep[0] != 0) {
        ret = rep[0];
    }
    close(fd);
    return ret;
}
}

#endif
