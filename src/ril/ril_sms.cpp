/*
 * sweet RIL: SMS (QMI WMS), 3GPP point to point messages.
 * Copyright (c) 2026 hmos2sweet. Apache-2.0.
 */
#include "ril.h"

#include <cstdlib>
#include <deque>
#include <thread>
#include <unistd.h>

namespace sweetril {
namespace {

enum : uint8_t {
    FMT_GW_PP = 0x06,
    STORAGE_UIM = 0x00,
    STORAGE_NV = 0x01,
    STORAGE_NONE = 0xFF,
    ACTION_TRANSFER_ONLY = 0x02,
    PROTOCOL_WCDMA = 0x01,
    MODE_GW = 0x01,
};
constexpr uint32_t NO_ACK = 0xFFFFFFFFu;
constexpr uint16_t WMS_LIST_MESSAGES = 0x0031;
constexpr uint16_t WMS_GET_ROUTES = 0x0033;
constexpr uint8_t TAG_MT_NOT_READ = 0x01;

struct PendingAck {
    uint32_t tid;
    bool onIms;
};
std::mutex g_ackMu;
std::deque<PendingAck> g_pendingAcks;

/* Does an SMS-DELIVER / SMS-STATUS-REPORT TPDU start at off and end exactly at the end of b? */
bool TpduFits(const std::vector<uint8_t> &b, size_t off)
{
    if (off >= b.size()) return false;
    uint8_t fo = b[off];
    size_t p = off + 1;
    uint8_t mti = fo & 0x03;
    if (mti == 0x02) {               /* status report: MR, RA, SCTS, DT, ST (+ optional fields) */
        if (p + 2 > b.size()) return false;
        size_t ra = 2 + (b[p + 1] + 1) / 2;
        return p + 1 + ra + 7 + 7 + 1 <= b.size();
    }
    if (mti != 0x00) return false;   /* SMS-DELIVER */
    if (p >= b.size()) return false;
    size_t oa = 2 + (b[p] + 1) / 2;  /* digits, TON/NPI, BCD */
    p += oa;
    if (p + 2 + 7 + 1 > b.size()) return false;
    uint8_t dcs = b[p + 1];
    p += 2 + 7;
    uint8_t udl = b[p++];
    int alphabet = 0;                /* 0 GSM 7 bit, 1 8 bit, 2 UCS2 */
    if ((dcs & 0xC0) == 0x00) alphabet = (dcs >> 2) & 0x03;
    else if ((dcs & 0xF0) == 0xF0) alphabet = (dcs & 0x04) ? 1 : 0;
    else if ((dcs & 0xF0) == 0xE0) alphabet = 2;
    if (alphabet == 3) alphabet = 1;
    size_t ud = alphabet == 0 ? (size_t(udl) * 7 + 7) / 8 : udl;
    return p + ud == b.size();
}

/* QMI's transfer-route MT message carries the bare TPDU (the SMSC address comes in TLV 0x15); telephony wants
 * the SMSC address (length-prefixed, 00 = none) in front, as for the stored messages */
std::vector<uint8_t> WithSmsc(const std::vector<uint8_t> &raw, const std::vector<uint8_t> &smsc)
{
    if (raw.empty()) return raw;
    bool withSmsc = raw[0] < raw.size() && TpduFits(raw, size_t(raw[0]) + 1);
    if (withSmsc || !TpduFits(raw, 0)) {
        return raw;
    }
    std::vector<uint8_t> out;
    if (smsc.size() >= 2 && smsc[0] == smsc.size() - 1 && smsc[0] <= 11) {
        out = smsc;                  /* already 3GPP: length, TON/NPI, BCD digits */
    } else {
        out.push_back(0x00);
    }
    out.insert(out.end(), raw.begin(), raw.end());
    return out;
}

void RespondSimple(const ReqDataInfo *req, int32_t err)
{
    Ril::Get().Respond(D_SMS, req, err, nullptr, 0);
}

/* raw 3GPP message = SMSC address (length-prefixed, "00" = default) + TPDU */
std::vector<uint8_t> BuildRaw(const std::string &smscHex, const std::string &pduHex)
{
    std::vector<uint8_t> raw;
    std::vector<uint8_t> smsc = HexDecode(smscHex.c_str());
    if (smsc.empty()) {
        raw.push_back(0x00);
    } else {
        raw.insert(raw.end(), smsc.begin(), smsc.end());
    }
    std::vector<uint8_t> pdu = HexDecode(pduHex.c_str());
    raw.insert(raw.end(), pdu.begin(), pdu.end());
    return raw;
}

void DeliverIncoming(const std::vector<uint8_t> &raw, uint32_t ackTid, bool onIms = false)
{
    if (raw.empty()) return;
    /* TP-MTI of the first TPDU octet after the SMSC address */
    size_t smscLen = raw[0];
    uint8_t mti = (smscLen + 1 < raw.size()) ? (raw[smscLen + 1] & 0x03) : 0;
    std::string hex = HexEncode(raw);
    {
        std::lock_guard<std::mutex> lk(g_ackMu);
        g_pendingAcks.push_back({ackTid, onIms});
    }
    Ril &r = Ril::Get();
    if (mti == 0x02) {
        Klog("SMS status report (%zu bytes)", raw.size());
        r.Notify(D_SMS, 0, HNOTI_SMS_STATUS_REPORT, hex.c_str(), hex.size());
    } else {
        Klog("new SMS (%zu bytes)", raw.size());
        HRilSmsResponse rsp = {};
        rsp.pdu = const_cast<char *>(hex.c_str());
        r.Notify(D_SMS, 0, HNOTI_SMS_NEW_SMS, &rsp, hex.size());
    }
}

void ReadStoredAndDeliver(uint8_t storage, uint32_t index)
{
    std::vector<uint8_t> w(5);
    w[0] = storage;
    for (int i = 0; i < 4; i++) w[1 + i] = static_cast<uint8_t>(index >> (8 * i));
    TlvWriter t;
    t.Raw(0x01, w.data(), w.size());
    t.U8(0x10, MODE_GW);
    QmiMsg m;
    if (!Ril::Get().wms.Request(WMS_RAW_READ, t, m) || !m.Ok() || !m.Has(0x01)) {
        return;
    }
    Reader r = m.R(0x01);
    r.U8(); /* tag */
    uint8_t fmt = r.U8();
    std::vector<uint8_t> raw = r.Bytes(r.U16());
    if (fmt == FMT_GW_PP && r.Ok()) {
        DeliverIncoming(raw, NO_ACK);
        /* the message lives on in the inbox now: free the slot */
        TlvWriter d;
        d.U8(0x01, storage).U32(0x10, index).U8(0x12, MODE_GW);
        QmiMsg dm;
        Ril::Get().wms.Request(WMS_DELETE, d, dm);
    }
}

void OnEventReport(const QmiMsg &m)
{
    if (m.Has(0x11)) {
        Reader r = m.R(0x11);
        uint8_t ackInd = r.U8();
        uint32_t tid = r.U32();
        uint8_t fmt = r.U8();
        std::vector<uint8_t> raw = r.Bytes(r.U16());
        if (!r.Ok() || fmt != FMT_GW_PP) {
            return;
        }
        std::vector<uint8_t> smsc;
        if (const auto *v = m.Get(0x15)) {
            smsc = *v;
        }
        uint8_t onIms = 0;
        m.GetU8(0x16, onIms);
        std::vector<uint8_t> full = WithSmsc(raw, smsc);
        Klog("SMS: MT tpdu %s smsc %s ims %u ack %u -> %s", HexEncode(raw).c_str(), HexEncode(smsc).c_str(), onIms,
            ackInd, full.size() != raw.size() ? "smsc added" : "as is");
        DeliverIncoming(full, ackInd == 0 ? tid : NO_ACK, onIms != 0);
    } else if (m.Has(0x10)) {
        Reader r = m.R(0x10);
        uint8_t storage = r.U8();
        uint32_t index = r.U32();
        if (r.Ok()) {
            ReadStoredAndDeliver(storage, index);
        }
    }
}

/* ------------------------------------------------------------ requests */
void ReqSendGsmSms(const ReqDataInfo *req, const char *const *data, size_t)
{
    std::string smsc = (data && data[0]) ? data[0] : "";
    std::string pdu = (data && data[1]) ? data[1] : "";
    Ril::Get().Post([req, smsc, pdu] {
        std::vector<uint8_t> raw = BuildRaw(smsc, pdu);
        std::vector<uint8_t> v;
        v.push_back(FMT_GW_PP);
        v.push_back(static_cast<uint8_t>(raw.size()));
        v.push_back(static_cast<uint8_t>(raw.size() >> 8));
        v.insert(v.end(), raw.begin(), raw.end());
        QmiMsg m;
        bool sent = Ril::Get().wms.Request(WMS_RAW_SEND, TlvWriter().Raw(0x01, v.data(), v.size()), m, 60000);
        HRilSmsResponse rsp = {};
        uint16_t ref = 0;
        m.GetU16(0x01, ref);
        rsp.msgRef = ref;
        static char empty[] = "";
        rsp.pdu = empty;
        int32_t err = QmiErr(sent, m);
        /* telephony's SmsSender marks a message failed for any errCode != 0 (ril_adapter passes it as is):
         * 0 on success, else the RP cause from the GSM/WCDMA cause TLV (-1 when the modem gave none) */
        rsp.errCode = 0;
        uint16_t rpCause = 0;
        if (err != HRIL_ERR_SUCCESS) {
            rsp.errCode = -1;
            if (m.Has(0x12)) {
                Reader r = m.R(0x12);
                rpCause = r.U16();
                rsp.errCode = rpCause ? rpCause : -1;
            }
        }
        Klog("send SMS: %s (ref %u, err %u, rp cause %u)", err == 0 ? "ok" : "failed", ref, m.error, rpCause);
        Ril::Get().Respond(D_SMS, req, err, &rsp, sizeof(rsp));
    });
}

void ReqSendSmsAck(const ReqDataInfo *req, const int32_t *data, size_t)
{
    bool success = data ? data[0] != 0 : true;
    int32_t cause = data ? data[1] : 0;
    Ril::Get().Post([req, success, cause] {
        uint32_t tid = NO_ACK;
        bool onIms = false;
        {
            std::lock_guard<std::mutex> lk(g_ackMu);
            if (!g_pendingAcks.empty()) {
                tid = g_pendingAcks.front().tid;
                onIms = g_pendingAcks.front().onIms;
                g_pendingAcks.pop_front();
            }
        }
        if (tid == NO_ACK) {
            RespondSimple(req, HRIL_ERR_SUCCESS);
            return;
        }
        uint8_t info[6] = {static_cast<uint8_t>(tid), static_cast<uint8_t>(tid >> 8), static_cast<uint8_t>(tid >> 16),
            static_cast<uint8_t>(tid >> 24), PROTOCOL_WCDMA, static_cast<uint8_t>(success ? 1 : 0)};
        TlvWriter w;
        w.Raw(0x01, info, 6);
        if (!success) {
            /* RP cause 22 memory capacity exceeded / 111 unspecified, TP cause */
            uint8_t f[2] = {static_cast<uint8_t>(cause == 0xD3 ? 22 : 111), static_cast<uint8_t>(cause ? cause : 0xFF)};
            w.Raw(0x11, f, 2);
        }
        if (onIms) {
            w.U8(0x12, 0x01);            /* the message came over IMS: ack it there */
        }
        QmiMsg m;
        bool sent = Ril::Get().wms.Request(WMS_SEND_ACK, w, m);
        Klog("SMS: ack tid %u %s%s: %s (err %u)", tid, success ? "ok" : "failed", onIms ? " (ims)" : "",
            sent && m.Ok() ? "sent" : "refused", m.error);
        RespondSimple(req, QmiErr(sent, m));
    });
}

void ReqWriteSimMessage(const ReqDataInfo *req, const HRilSmsWriteSms *data, size_t)
{
    if (data == nullptr) {
        RespondSimple(req, HRIL_ERR_INVALID_PARAMETER);
        return;
    }
    std::string smsc = data->smsc ? data->smsc : "";
    std::string pdu = data->pdu ? data->pdu : "";
    Ril::Get().Post([req, smsc, pdu] {
        std::vector<uint8_t> raw = BuildRaw(smsc, pdu);
        std::vector<uint8_t> v;
        v.push_back(STORAGE_UIM);
        v.push_back(FMT_GW_PP);
        v.push_back(static_cast<uint8_t>(raw.size()));
        v.push_back(static_cast<uint8_t>(raw.size() >> 8));
        v.insert(v.end(), raw.begin(), raw.end());
        QmiMsg m;
        bool sent = Ril::Get().wms.Request(WMS_RAW_WRITE, TlvWriter().Raw(0x01, v.data(), v.size()), m);
        RespondSimple(req, QmiErr(sent, m));
    });
}

void ReqDelSimMessage(const ReqDataInfo *req, const int32_t *data, size_t)
{
    int32_t index = data ? *data : 0;
    Ril::Get().Post([req, index] {
        TlvWriter w;
        w.U8(0x01, STORAGE_UIM).U32(0x10, static_cast<uint32_t>(index > 0 ? index - 1 : 0)).U8(0x12, MODE_GW);
        QmiMsg m;
        bool sent = Ril::Get().wms.Request(WMS_DELETE, w, m);
        RespondSimple(req, QmiErr(sent, m));
    });
}

void ReqSetSmscAddr(const ReqDataInfo *req, const HRilServiceCenterAddress *data, size_t)
{
    if (data == nullptr || data->address == nullptr) {
        RespondSimple(req, HRIL_ERR_INVALID_PARAMETER);
        return;
    }
    std::string addr = data->address;
    int32_t tosca = data->tosca;
    Ril::Get().Post([req, addr, tosca] {
        TlvWriter w;
        w.Str(0x01, addr);
        char type[4];
        snprintf(type, sizeof(type), "%03d", tosca > 0 ? tosca : (addr[0] == '+' ? 145 : 129));
        w.Raw(0x10, type, 3);
        QmiMsg m;
        bool sent = Ril::Get().wms.Request(WMS_SET_SMSC_ADDRESS, w, m);
        RespondSimple(req, QmiErr(sent, m));
    });
}

void ReqGetSmscAddr(const ReqDataInfo *req)
{
    Ril::Get().Post([req] {
        QmiMsg m;
        bool sent = Ril::Get().wms.Request(WMS_GET_SMSC_ADDRESS, m);
        if (!sent || !m.Ok() || !m.Has(0x01)) {
            RespondSimple(req, HRIL_ERR_GENERIC_FAILURE);
            return;
        }
        Reader r = m.R(0x01);
        std::string type = r.Str(3);
        std::string addr = r.Str8();
        HRilServiceCenterAddress a = {};
        a.tosca = atoi(type.c_str());
        if (a.tosca == 0) a.tosca = (!addr.empty() && addr[0] == '+') ? 145 : 129;
        a.address = const_cast<char *>(addr.c_str());
        Ril::Get().Respond(D_SMS, req, HRIL_ERR_SUCCESS, &a, sizeof(a));
    });
}

void ReqSetCBConfig(const ReqDataInfo *req, const HRilCBConfigInfo *, size_t)
{
    RespondSimple(req, HRIL_ERR_SUCCESS);
}

void ReqNotImplemented(const ReqDataInfo *req)
{
    RespondSimple(req, HRIL_ERR_VENDOR_NOT_IMPLEMENT);
}

void ReqCdmaNotSupported(const ReqDataInfo *req, const char *, size_t)
{
    RespondSimple(req, HRIL_ERR_GENERIC_FAILURE);
}

void ReqCdmaCbNotSupported(const ReqDataInfo *req, const HRilCdmaCBConfigInfo *, size_t)
{
    RespondSimple(req, HRIL_ERR_GENERIC_FAILURE);
}

void ReqCdmaWriteNotSupported(const ReqDataInfo *req, const HRilSmsWriteSms *, size_t)
{
    RespondSimple(req, HRIL_ERR_GENERIC_FAILURE);
}

void ReqCdmaWriteV2NotSupported(const ReqDataInfo *req, const HRilSmsWriteCdmaSms *, size_t)
{
    RespondSimple(req, HRIL_ERR_GENERIC_FAILURE);
}

void ReqCdmaDelNotSupported(const ReqDataInfo *req, const int32_t *, size_t)
{
    RespondSimple(req, HRIL_ERR_GENERIC_FAILURE);
}

void ReqSetSmsMemoryStatus(const ReqDataInfo *req, int32_t available)
{
    Ril::Get().Post([req, available] {
        QmiMsg m;
        bool sent = Ril::Get().wms.Request(WMS_SET_MEMORY_STATUS,
            TlvWriter().U8(0x01, available ? 1 : 0), m);
        RespondSimple(req, sent ? HRIL_ERR_SUCCESS : HRIL_ERR_CMD_SEND_FAILURE);
    });
}
std::string TlvIds(const QmiMsg &m)
{
    std::string ids;
    for (const auto &t : m.tlv) {
        char b[16];
        snprintf(b, sizeof(b), " %02x/%zu", t.first, t.second.size());
        ids += b;
    }
    return ids;
}

/*
 * Messages left in the modem's storage. A route that stores (class 2 on the SIM, or whatever One UI's RIL
 * set while the session runs) only sends the storage index, and an indication missed while hril was not
 * up loses it: every MT_NOT_READ message on the SIM and in the modem's NV is read, delivered and freed.
 */
void SweepStored(const char *why)
{
    int found = 0;
    for (uint8_t storage : {STORAGE_UIM, STORAGE_NV}) {
        QmiMsg m;
        TlvWriter w;
        w.U8(0x01, storage).U8(0x10, TAG_MT_NOT_READ).U8(0x11, MODE_GW);
        if (!Ril::Get().wms.Request(WMS_LIST_MESSAGES, w, m) || !m.Ok() || !m.Has(0x01)) {
            continue;
        }
        Reader r = m.R(0x01);
        uint32_t n = r.U32();
        std::vector<uint32_t> idx;
        for (uint32_t i = 0; i < n && r.Ok(); i++) {
            uint32_t index = r.U32();
            r.U8(); /* tag */
            if (r.Ok()) {
                idx.push_back(index);
            }
        }
        for (uint32_t index : idx) {
            Klog("SMS: unread message %u in %s storage (%s)", index, storage == STORAGE_UIM ? "SIM" : "modem", why);
            ReadStoredAndDeliver(storage, index);
            found++;
        }
    }
    if (found) {
        Klog("SMS: %d stored message(s) delivered", found);
    }
}
} // namespace

void SmsOnUp()
{
    Ril &r = Ril::Get();
    static bool handlerSet = false;
    if (!handlerSet) {
        handlerSet = true;
        r.wms.OnIndication([](const QmiMsg &m) {
            /* every WMS indication is logged: MT messages that never reach us are the open question */
            Klog("SMS: WMS indication 0x%04x tlvs%s", m.msgId, TlvIds(m).c_str());
            if (m.msgId == WMS_EVENT_REPORT_IND) {
                Ril::Get().Post([m] { OnEventReport(m); });
            }
        });
        /* stored messages: once hril is surely up, then every 60 s */
        std::thread([] {
            sleep(45);
            for (;;) {
                Ril::Get().Post([] { SweepStored("periodic check"); });
                sleep(60);
            }
        }).detach();
    }
    /* every 3GPP class comes to us (transfer only); we ack after the
     * telephony stack has stored it */
    std::vector<uint8_t> routes;
    const uint8_t classes[] = {0, 1, 2, 3, 4};
    routes.push_back(sizeof(classes));
    routes.push_back(0);
    for (uint8_t c : classes) {
        routes.push_back(0x00);                  /* point to point */
        routes.push_back(c);                     /* message class */
        routes.push_back(c == 2 ? STORAGE_UIM : STORAGE_NONE);
        routes.push_back(c == 2 ? 0x01 : ACTION_TRANSFER_ONLY); /* class 2: store on SIM and notify */
    }
    TlvWriter w;
    w.Raw(0x01, routes.data(), routes.size());
    w.U8(0x10, 0x01); /* status reports to the client */
    QmiMsg m;
    bool routesSet = false;
    if (ModemOwned() || !ParamOn("persist.sweet.leave_sms_routes", false)) {
        /* the routes are the modem's, not the client's: with One UI's modem Samsung's stay */
        routesSet = r.wms.Request(WMS_SET_ROUTES, w, m) && m.Ok();
    }
    uint8_t on = 1;
    QmiMsg e;
    r.wms.Request(WMS_SET_EVENT_REPORT, TlvWriter().Raw(0x10, &on, 1), e);
    Klog("SMS: routes %s, event report %s", routesSet ? "set" : "FAILED",
        e.Ok() ? "on" : "FAILED");
    QmiMsg gr;
    if (r.wms.Request(WMS_GET_ROUTES, gr) && gr.Ok() && gr.Has(0x01)) {
        Klog("SMS: modem routes now %s", HexEncode(*gr.Get(0x01)).c_str());
    }
}

const HRilSmsReq g_smsOps = {
    .SendGsmSms = ReqSendGsmSms,
    .SendSmsAck = ReqSendSmsAck,
    .SendCdmaSms = ReqCdmaNotSupported,
    .SendCdmaAck = ReqCdmaNotSupported,
    .AddSimMessage = ReqWriteSimMessage,
    .DelSimMessage = ReqDelSimMessage,
    .UpdateSimMessage = ReqWriteSimMessage,
    .SetSmscAddr = ReqSetSmscAddr,
    .GetSmscAddr = ReqGetSmscAddr,
    .SetCBConfig = ReqSetCBConfig,
    .GetCBConfig = ReqNotImplemented,
    .GetCdmaCBConfig = ReqNotImplemented,
    .SetCdmaCBConfig = ReqCdmaCbNotSupported,
    .AddCdmaSimMessage = ReqCdmaWriteNotSupported,
    .AddCdmaSimMessageV2 = ReqCdmaWriteV2NotSupported,
    .DelCdmaSimMessage = ReqCdmaDelNotSupported,
    .UpdateCdmaSimMessage = ReqCdmaWriteNotSupported,
    .SetSmsMemoryStatus = ReqSetSmsMemoryStatus,
};

} // namespace sweetril
