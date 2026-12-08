// RTCP feedback helpers for the reSIProcate AAR (round 2).
// See resipsip_rtcp.h. Pure C, no dependencies.
#include "resipsip_rtcp.h"

#include <math.h>
#include <string.h>

static void p32(uint8_t* p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint32_t g32(const uint8_t* p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* RTCP header: V=2, P=0, count=FMT, PT, length (32-bit words - 1). */
static void rtcp_hdr(uint8_t* buf, int fmt, int pt, int total_len)
{
    buf[0] = (uint8_t)(0x80 | (fmt & 0x1F));
    buf[1] = (uint8_t)pt;
    int words = total_len / 4 - 1;
    buf[2] = (uint8_t)(words >> 8);
    buf[3] = (uint8_t)words;
}

int resip_rtcp_build_nack(uint8_t* buf, int cap, uint32_t ssrc_sender,
                          uint32_t ssrc_media, const uint16_t* seqs, int n)
{
    int pairs = 0, i = 0, off;
    if (!buf || !seqs || n <= 0) return -1;
    /* Count pairs first (a pair covers PID + the next 16 seqs). */
    while (i < n)
    {
        uint16_t pid = seqs[i];
        int j = i + 1;
        while (j < n && (uint16_t)(seqs[j] - pid) <= 17) j++;
        pairs++;
        i = j;
        if (pairs > 4) break;   /* cap: 64 missing seqs per packet */
    }
    if (pairs == 0 || pairs > 4) return -1;
    off = 12 + 4 * pairs;
    if (off > cap) return -1;
    rtcp_hdr(buf, RESIP_RTCP_FB_NACK_FMT, RESIP_RTCP_FB, off);
    p32(buf + 4, ssrc_sender);
    p32(buf + 8, ssrc_media);
    i = 0;
    {
        int p;
        for (p = 0; p < pairs; p++)
        {
            uint16_t pid = seqs[i], blp = 0;
            int j = i + 1;
            while (j < n && (uint16_t)(seqs[j] - pid) <= 17)
            {
                /* uint16_t difference: correct across the 65535->0 wrap
                 * (oSIP bug #2: the raw int difference goes negative). */
                int bit = (int)(uint16_t)(seqs[j] - pid) - 1;   /* 0..15 */
                if (bit >= 0 && bit < 16) blp |= (uint16_t)(1u << (15 - bit));
                j++;
            }
            buf[12 + 4 * p] = (uint8_t)(pid >> 8);
            buf[12 + 4 * p + 1] = (uint8_t)pid;
            buf[12 + 4 * p + 2] = (uint8_t)(blp >> 8);
            buf[12 + 4 * p + 3] = (uint8_t)blp;
            i = j;
        }
    }
    return off;
}

int resip_rtcp_parse_nack(const uint8_t* b, int len, uint32_t* ssrc_sender,
                          uint32_t* ssrc_media, uint16_t* seqs, int n)
{
    int plen, pairs, p, out = 0;
    if (!b || len < 12) return -1;
    if ((b[0] >> 6) != 2 || (b[0] & 0x1F) != RESIP_RTCP_FB_NACK_FMT ||
        b[1] != RESIP_RTCP_FB)
        return -1;
    plen = ((b[2] << 8) | b[3]) * 4 + 4;
    if (plen < 12 || plen > len || (plen - 12) % 4 != 0) return -1;
    if (ssrc_sender) *ssrc_sender = g32(b + 4);
    if (ssrc_media) *ssrc_media = g32(b + 8);
    pairs = (plen - 12) / 4;
    for (p = 0; p < pairs; p++)
    {
        uint16_t pid = (uint16_t)((b[12 + 4 * p] << 8) | b[12 + 4 * p + 1]);
        uint16_t blp = (uint16_t)((b[12 + 4 * p + 2] << 8) | b[12 + 4 * p + 3]);
        int i;
        if (out < n) seqs[out++] = pid;
        for (i = 0; i < 16; i++)
        {
            if (blp & (uint16_t)(1u << (15 - i)))
            {
                if (out < n) seqs[out++] = (uint16_t)(pid + i + 1);
            }
        }
    }
    return out;
}

int resip_rtcp_is_rtcp(const uint8_t* b, int len)
{
    if (!b || len < 8) return 0;
    if ((b[0] >> 6) != 2) return 0;
    if (b[1] < 200 || b[1] > 207) return 0;
    int plen = ((b[2] << 8) | b[3]) * 4 + 4;
    if (plen < 8 || plen > len) return 0;
    return 1;
}

int resip_rtcp_parse_rr(const uint8_t* b, int len, uint32_t my_ssrc,
                        uint8_t* fraction_lost, uint32_t* jitter,
                        uint32_t* lsr, uint32_t* dlsr)
{
    int off = 0;
    if (!b || len < 8) return -1;
    /* Walk the compound packet: each sub-packet's length field counts
     * 32-bit words minus one. */
    while (off + 8 <= len)
    {
        if ((b[off] >> 6) != 2) return -1;
        int pt = b[off + 1];
        int plen = ((b[off + 2] << 8) | b[off + 3]) * 4 + 4;
        if (plen < 8 || off + plen > len) return -1;
        if (pt == RESIP_RTCP_RR || pt == RESIP_RTCP_SR)
        {
            int rc = (int)(b[off] & 0x1F);  /* report block count */
            /* RR: 4 (header) + 4 (sender SSRC) + rc*24. SR: + 20 sender info. */
            int base = (pt == RESIP_RTCP_SR) ? off + 28 : off + 8;
            int k;
            for (k = 0; k < rc; k++)
            {
                int blk = base + k * 24;
                if (blk + 24 > off + plen) break;
                if (g32(b + blk) != my_ssrc) continue;
                /* Report block (24 bytes): SSRC_1, fraction(1)+lost(3),
                 * ext highest seq, jitter, LSR, DLSR. */
                if (fraction_lost) *fraction_lost = b[blk + 4];
                if (jitter) *jitter = g32(b + blk + 12);
                if (lsr) *lsr = g32(b + blk + 16);
                if (dlsr) *dlsr = g32(b + blk + 20);
                return 0;
            }
            /* No block for us in this RR/SR — keep walking the compound. */
        }
        off += plen;
    }
    return -1;
}

/* --- Adaptive Opus bitrate (oSIP oc_adapt pattern) ------------------ */

const int resip_opus_bitrates[RESIP_OPUS_LEVELS] = {16000, 24000, 32000, 48000};

void resip_opus_adapt_init(resip_opus_adapt_t* s)
{
    if (!s) return;
    s->level = 2;       /* 32000 bps (the round-1 fixed bitrate) */
    s->good = 0;
    s->loss_perc = 10;  /* the round-1 fixed OPUS_SET_PACKET_LOSS_PERC */
}

int resip_opus_adapt(resip_opus_adapt_t* s, double loss_pct, double rtt_ms,
                     int fresh)
{
    int old_level, old_loss;
    if (!s) return 0;
    old_level = s->level;
    old_loss = s->loss_perc;
    if (loss_pct >= 0)
    {
        int want = (int)ceil(loss_pct);
        if (want < 2) want = 2;
        if (want > 30) want = 30;
        s->loss_perc = want;
    }
    if (fresh && loss_pct >= 0)
    {
        if (loss_pct >= 10.0 || (rtt_ms >= 0 && rtt_ms > 800.0))
        {
            s->level -= 2;
            s->good = 0;
        } /* bad line: drop fast */
        else if (loss_pct >= 3.0 || (rtt_ms >= 0 && rtt_ms > 500.0))
        {
            s->level -= 1;
            s->good = 0;
        }
        else if (loss_pct < 1.0 && ++s->good >= 2)
        {
            s->level += 1;
            s->good = 0;
        } /* clean for ~2 evaluations: one step up */
        else if (loss_pct >= 1.0)
        {
            s->good = 0;
        }
        if (s->level < 0) s->level = 0;
        if (s->level > RESIP_OPUS_LEVELS - 1) s->level = RESIP_OPUS_LEVELS - 1;
    }
    return (s->level != old_level || s->loss_perc != old_loss) ? 1 : 0;
}

int resip_opus_adapt_bitrate(const resip_opus_adapt_t* s)
{
    if (!s) return 32000;
    if (s->level < 0) return resip_opus_bitrates[0];
    if (s->level >= RESIP_OPUS_LEVELS)
        return resip_opus_bitrates[RESIP_OPUS_LEVELS - 1];
    return resip_opus_bitrates[s->level];
}

/* --- RTX retransmit cache -------------------------------------------- */

void resip_rtx_init(resip_rtx_t* c)
{
    if (!c) return;
    memset(c, 0, sizeof(*c));
}

void resip_rtx_store(resip_rtx_t* c, uint16_t seq, uint32_t ts,
                     const uint8_t* pl, int len)
{
    resip_rtx_slot_t* s;
    if (!c || !pl || len <= 0) return;
    if (len > RESIP_RTX_MAXPL) len = RESIP_RTX_MAXPL;
    s = &c->slot[seq % RESIP_RTX_SLOTS];
    s->seq = seq;
    s->ts = ts;
    s->len = len;
    memcpy(s->data, pl, (size_t)len);
}

int resip_rtx_fetch(const resip_rtx_t* c, uint16_t seq, uint32_t* ts,
                    uint8_t* out, int cap)
{
    const resip_rtx_slot_t* s;
    if (!c || !out || cap <= 0) return -1;
    s = &c->slot[seq % RESIP_RTX_SLOTS];
    if (s->len <= 0 || s->seq != seq) return -1;  /* never sent / evicted */
    if (s->len > cap) return -1;
    if (ts) *ts = s->ts;
    memcpy(out, s->data, (size_t)s->len);
    return s->len;
}
