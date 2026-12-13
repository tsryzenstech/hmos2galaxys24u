/*
 * sweet RIL core: entry point, reporting, worker thread, modem requests.
 * Copyright (c) 2026 hmos2sweet. Apache-2.0.
 */
#include "ril.h"

#include <cstring>

#include <cstdlib>
#include <unistd.h>

namespace sweetril {

Ril &Ril::Get()
{
    static Ril r;
    return r;
}

int SlotOf(const ReqDataInfo *req)
{
    return req ? static_cast<int>(req->slotId) : 0;
}

void Ril::Respond(int domain, const ReqDataInfo *req, int32_t err, const void *data, size_t len)
{
    if (report_ == nullptr || req == nullptr) {
        return;
    }
    struct ReportInfo ri = {};
    ri.requestInfo = const_cast<ReqDataInfo *>(req);
    ri.notifyId = 0;
    ri.type = HRIL_RESPONSE;
    ri.error = static_cast<HRilErrNumber>(err);
    int32_t slot = SlotOf(req);
    const uint8_t *d = static_cast<const uint8_t *>(data);
    switch (domain) {
        case D_CALL: report_->OnCallReport(slot, ri, d, len); break;
        case D_DATA: report_->OnDataReport(slot, ri, d, len); break;
        case D_MODEM: report_->OnModemReport(slot, ri, d, len); break;
        case D_NETWORK: report_->OnNetworkReport(slot, ri, d, len); break;
        case D_SIM: report_->OnSimReport(slot, ri, d, len); break;
        case D_SMS: report_->OnSmsReport(slot, ri, d, len); break;
        default: break;
    }
}

void Ril::Notify(int domain, int32_t slot, int32_t notifyId, const void *data, size_t len)
{
    if (report_ == nullptr) {
        return;
    }
    struct ReportInfo ri = {};
    ri.requestInfo = nullptr;
    ri.notifyId = notifyId;
    ri.type = HRIL_NOTIFICATION;
    ri.error = HRIL_ERR_SUCCESS;
    const uint8_t *d = static_cast<const uint8_t *>(data);
    switch (domain) {
        case D_CALL: report_->OnCallReport(slot, ri, d, len); break;
        case D_DATA: report_->OnDataReport(slot, ri, d, len); break;
        case D_MODEM: report_->OnModemReport(slot, ri, d, len); break;
        case D_NETWORK: report_->OnNetworkReport(slot, ri, d, len); break;
        case D_SIM: report_->OnSimReport(slot, ri, d, len); break;
        case D_SMS: report_->OnSmsReport(slot, ri, d, len); break;
        default: break;
    }
}

void Ril::Post(std::function<void()> fn)
{
    {
        std::lock_guard<std::mutex> lk(qMu_);
        queue_.push_back(std::move(fn));
    }
    qCv_.notify_one();
}

void Ril::Worker()
{
    for (;;) {
        std::function<void()> fn;
        {
            std::unique_lock<std::mutex> lk(qMu_);
            qCv_.wait(lk, [this] { return !queue_.empty(); });
            fn = std::move(queue_.front());
            queue_.erase(queue_.begin());
        }
        fn();
    }
}

void Ril::Init(const struct HRilReport *ops)
{
    report_ = ops;
    InstallSsOps(g_callOps);
    std::thread([this] { Worker(); }).detach();
    auto &w = ServiceWatcher::Get();
    for (QmiClient *c : {&dms, &nas, &uim, &voice, &wms, &wds, &wda}) {
        w.Add(c);
    }
    dms.OnUp(ModemOnUp);
    uim.OnUp(SimOnUp);
    nas.OnUp(NetworkOnUp);
    voice.OnUp(CallOnUp);
    wms.OnUp(SmsOnUp);
    wda.OnUp(DataOnUp);
    ImsInit();
    w.Start();
    Klog("vendor library loaded, waiting for the modem's QMI services");
    SimRegisterExt();
}

/* ================================================================ MODEM */
namespace {
enum DmsOperatingMode : uint8_t {
    DMS_MODE_ONLINE = 0,
    DMS_MODE_LOW_POWER = 1,
    DMS_MODE_OFFLINE = 3,
};

void NotifyRadioState(int slot, int st)
{
    if (slot < 0 || slot >= 2) slot = 0;
    Ril &r = Ril::Get();
    {
        std::lock_guard<std::mutex> lk(r.stateMu);
        r.radioState[slot] = st;
    }
    int32_t v = st;
    r.Notify(D_MODEM, slot, HNOTI_MODEM_RADIO_STATE_UPDATED, &v, sizeof(v));
}

int ReadRadioState()
{
    QmiMsg m;
    if (!Ril::Get().dms.Request(DMS_GET_OPERATING_MODE, m) || !m.Ok()) {
        return HRIL_RADIO_POWER_STATE_UNAVAILABLE;
    }
    uint8_t mode = DMS_MODE_LOW_POWER;
    m.GetU8(0x01, mode);
    return mode == DMS_MODE_ONLINE ? HRIL_RADIO_POWER_STATE_ON : HRIL_RADIO_POWER_STATE_OFF;
}

/*
 * The modem is One UI's: a OneOS session borrows it and gives it back. HarmonyOS' radio switch (airplane mode,
 * power off) is the guest's own, so it never changes the modem's operating mode: Samsung's RIL would not know
 * and One UI would come back without service.
 */
static int32_t g_guestRadio[2] = {1, 0};

void ReqSetRadioState(const ReqDataInfo *req, int32_t fun, int32_t rst)
{
    Ril::Get().Post([req, fun, rst] {
        Ril &r = Ril::Get();
        (void)rst;
        int slot = SlotOf(req);
        if (slot < 0 || slot >= 2) slot = 0;
        g_guestRadio[slot] = (fun == 1) ? 1 : 0;
        if (slot != 0) {
            r.Respond(D_MODEM, req, HRIL_ERR_SUCCESS, nullptr, 0);
            NotifyRadioState(slot, g_guestRadio[slot] ? HRIL_RADIO_POWER_STATE_ON : HRIL_RADIO_POWER_STATE_OFF);
            return;
        }
        if (ModemOwned()) {
            uint8_t mode = g_guestRadio[0] ? DMS_MODE_ONLINE : DMS_MODE_LOW_POWER;
            QmiMsg m;
            bool sent = r.dms.Request(DMS_SET_OPERATING_MODE, TlvWriter().U8(0x01, mode), m, 30000);
            Klog("SetRadioState slot=0 fun=%d -> mode %u, %s (err %u)", fun, mode, sent && m.Ok() ? "ok" : "failed", m.error);
        }
        int32_t st = ReadRadioState();
        Klog("SetRadioState slot=0 fun=%d: the guest's switch only, the modem is %s", fun,
             st == HRIL_RADIO_POWER_STATE_ON ? "online" : "not online");
        r.Respond(D_MODEM, req, HRIL_ERR_SUCCESS, nullptr, 0);
        NotifyRadioState(0, g_guestRadio[0] && st == HRIL_RADIO_POWER_STATE_ON ? HRIL_RADIO_POWER_STATE_ON
                                                                               : HRIL_RADIO_POWER_STATE_OFF);
        if (g_guestRadio[0] && st == HRIL_RADIO_POWER_STATE_ON) {
            NetworkRefresh(true);
        }
    });
}

void ReqGetRadioState(const ReqDataInfo *req)
{
    Ril::Get().Post([req] {
        int slot = SlotOf(req);
        if (slot < 0 || slot >= 2) slot = 0;
        if (slot != 0) {
            int32_t st = g_guestRadio[slot] ? HRIL_RADIO_POWER_STATE_ON : HRIL_RADIO_POWER_STATE_OFF;
            Ril::Get().Respond(D_MODEM, req, HRIL_ERR_SUCCESS, &st, sizeof(st));
            return;
        }
        int32_t st = ReadRadioState();
        if (st == HRIL_RADIO_POWER_STATE_UNAVAILABLE) {
            Ril::Get().Respond(D_MODEM, req, HRIL_ERR_GENERIC_FAILURE, nullptr, 0);
            return;
        }
        if (!g_guestRadio[0]) {
            st = HRIL_RADIO_POWER_STATE_OFF;
        }
        Ril::Get().Respond(D_MODEM, req, HRIL_ERR_SUCCESS, &st, sizeof(st));
    });
}

void RespondId(const ReqDataInfo *req, uint8_t tlv)
{
    Ril::Get().Post([req, tlv] {
        QmiMsg m;
        bool sent = Ril::Get().dms.Request(DMS_GET_IDS, m);
        std::string s;
        if (!sent || !m.Ok() || !m.GetStr(tlv, s) || s.empty()) {
            Ril::Get().Respond(D_MODEM, req, sent ? HRIL_ERR_GENERIC_FAILURE : HRIL_ERR_CMD_SEND_FAILURE, nullptr, 0);
            return;
        }
        Ril::Get().Respond(D_MODEM, req, HRIL_ERR_SUCCESS, s.c_str(), s.size());
    });
}

void ReqGetImei(const ReqDataInfo *req)
{
    RespondId(req, 0x11);
}

void ReqGetImeiSv(const ReqDataInfo *req)
{
    RespondId(req, 0x13);
}

void ReqGetMeid(const ReqDataInfo *req)
{
    RespondId(req, 0x12);
}

void ReqGetVoiceRadioTechnology(const ReqDataInfo *req)
{
    Ril::Get().Post([req] {
        HRilVoiceRadioInfo info = {};
        FillVoiceRadioInfo(info);
        Ril::Get().Respond(D_MODEM, req, HRIL_ERR_SUCCESS, &info, sizeof(info));
    });
}

void ReqGetBasebandVersion(const ReqDataInfo *req)
{
    Ril::Get().Post([req] {
        QmiMsg m;
        bool sent = Ril::Get().dms.Request(DMS_GET_REVISION, m);
        std::string s;
        if (!sent || !m.Ok() || !m.GetStr(0x01, s)) {
            Ril::Get().Respond(D_MODEM, req, HRIL_ERR_GENERIC_FAILURE, nullptr, 0);
            return;
        }
        Ril::Get().Respond(D_MODEM, req, HRIL_ERR_SUCCESS, s.c_str(), s.size());
    });
}

void ReqShutDown(const ReqDataInfo *req)
{
    Ril::Get().Post([req] {
        /* the modem stays as One UI left it (see ReqSetRadioState) */
        if (ModemOwned()) {
            QmiMsg m;
            Ril::Get().dms.Request(DMS_SET_OPERATING_MODE, TlvWriter().U8(0x01, DMS_MODE_LOW_POWER), m, 10000);
        } else {
            ImsRestoreOneUi();
            Klog("ShutDown: restored One UI modem state");
            Klog("ShutDown: the modem is left to One UI");
        }
        Ril::Get().Respond(D_MODEM, req, HRIL_ERR_SUCCESS, nullptr, 0);
    });
}
} // namespace

void ModemOnUp()
{
    int st = ReadRadioState();
    Klog("modem up, radio %s", st == HRIL_RADIO_POWER_STATE_ON ? "on" : "off");
    NotifyRadioState(0, st == HRIL_RADIO_POWER_STATE_UNAVAILABLE ? HRIL_RADIO_POWER_STATE_OFF : st);
    NotifyRadioState(1, HRIL_RADIO_POWER_STATE_OFF);
}

const HRilModemReq g_modemOps = {
    .SetRadioState = ReqSetRadioState,
    .GetRadioState = ReqGetRadioState,
    .GetImei = ReqGetImei,
    .GetImeiSv = ReqGetImeiSv,
    .GetMeid = ReqGetMeid,
    .GetVoiceRadioTechnology = ReqGetVoiceRadioTechnology,
    .GetBasebandVersion = ReqGetBasebandVersion,
    .ShutDown = ReqShutDown,
};

} // namespace sweetril

/* --------------------------------------------------------- entry point */
/*
 * The ops tables are handed out as copies followed by zeroed space. HarmonyOS 7's libhril (OpenHarmony 6) has
 * more entries at the end of HRilSimReq and HRilDataReq than the 5.1 headers, and Huawei may append its own:
 * an entry past the end of a table we built reads as nullptr, which libhril answers as "not supported",
 * instead of whatever follows the table in memory.
 */
namespace {
template <typename T> struct Padded {
    T ops;
    void *spare[64];
};
Padded<HRilCallReq> g_callPad;
Padded<HRilSimReq> g_simPad;
Padded<HRilSmsReq> g_smsPad;
Padded<HRilDataReq> g_dataPad;
Padded<HRilNetworkReq> g_networkPad;
Padded<HRilModemReq> g_modemPad;
Padded<HRilOps> g_opsPad;

template <typename T> const T *Pad(Padded<T> &dst, const T &src)
{
    memset(&dst, 0, sizeof(dst));
    memcpy(&dst.ops, &src, sizeof(T));
    return &dst.ops;
}
} // namespace

extern "C" {
__attribute__((visibility("default"))) const HRilOps *RilInitOps(const struct HRilReport *reportOps)
{
    sweetril::Ril::Get().Init(reportOps);
    HRilOps ops = {};
    ops.version = HRIL_VERSION;
    ops.callOps = Pad(g_callPad, sweetril::g_callOps);
    ops.simOps = Pad(g_simPad, sweetril::g_simOps);
    ops.smsOps = Pad(g_smsPad, sweetril::g_smsOps);
    ops.dataOps = Pad(g_dataPad, sweetril::g_dataOps);
    ops.networkOps = Pad(g_networkPad, sweetril::g_networkOps);
    ops.modemOps = Pad(g_modemPad, sweetril::g_modemOps);
    return Pad(g_opsPad, ops);
}
}
