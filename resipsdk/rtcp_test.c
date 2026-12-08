// rtcp_test.c — host unit test for resipsip_rtcp.c (round 2).
// NACK build/parse round-trip (incl. wraparound + multi-pair), RR parse,
// is_rtcp, adaptive-Opus ladder, RTX cache. Pure C, no deps.
// Exit 0 = ALL PASSED.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "resipsip_rtcp.h"

static int failures = 0;
static void check(const char* what, int cond)
{
    printf("%s %s\n", cond ? "PASS" : "FAIL", what);
    if (!cond) ++failures;
}

/* Build a NACK for the given seqs, parse it back, and check the seqs
 * come back identical (same order, same count). */
static void check_roundtrip(const uint16_t* seqs, int n, const char* label)
{
    uint8_t buf[64];
    uint16_t back[64];
    uint32_t ss = 0, sm = 0;
    int len = resip_rtcp_build_nack(buf, sizeof(buf), 0x11223344, 0x55667788,
                                    seqs, n);
    char what[96];
    snprintf(what, sizeof(what), "nack roundtrip %s (build)", label);
    check(what, len > 0);
    if (len <= 0) return;
    int m = resip_rtcp_parse_nack(buf, len, &ss, &sm, back, 64);
    snprintf(what, sizeof(what), "nack roundtrip %s (count %d==%d)", label, m, n);
    check(what, m == n);
    snprintf(what, sizeof(what), "nack roundtrip %s (ssrcs)", label);
    check(what, ss == 0x11223344 && sm == 0x55667788);
    int ok = (m == n);
    for (int i = 0; ok && i < n; i++) ok = (back[i] == seqs[i]);
    snprintf(what, sizeof(what), "nack roundtrip %s (seqs)", label);
    check(what, ok);
}

/* Build a minimal RR packet (one report block) by hand. */
static int build_rr(uint8_t* buf, uint32_t ssrc, uint32_t ssrc1,
                    uint8_t fraction, uint32_t jitter, uint32_t lsr,
                    uint32_t dlsr)
{
    buf[0] = 0x81; buf[1] = 201; buf[2] = 0; buf[3] = 7;  /* RR, RC=1, 1 block */
    buf[4] = (uint8_t)(ssrc >> 24); buf[5] = (uint8_t)(ssrc >> 16);
    buf[6] = (uint8_t)(ssrc >> 8); buf[7] = (uint8_t)ssrc;
    buf[8] = (uint8_t)(ssrc1 >> 24); buf[9] = (uint8_t)(ssrc1 >> 16);
    buf[10] = (uint8_t)(ssrc1 >> 8); buf[11] = (uint8_t)ssrc1;
    buf[12] = fraction; buf[13] = 0; buf[14] = 0; buf[15] = 5;  /* lost=5 */
    buf[16] = 0; buf[17] = 0; buf[18] = 0x12; buf[19] = 0x34;   /* ext seq */
    buf[20] = (uint8_t)(jitter >> 24); buf[21] = (uint8_t)(jitter >> 16);
    buf[22] = (uint8_t)(jitter >> 8); buf[23] = (uint8_t)jitter;
    buf[24] = (uint8_t)(lsr >> 24); buf[25] = (uint8_t)(lsr >> 16);
    buf[26] = (uint8_t)(lsr >> 8); buf[27] = (uint8_t)lsr;
    buf[28] = (uint8_t)(dlsr >> 24); buf[29] = (uint8_t)(dlsr >> 16);
    buf[30] = (uint8_t)(dlsr >> 8); buf[31] = (uint8_t)dlsr;
    return 32;
}

int main(void)
{
    /* --- NACK round-trips --- */
    {
        uint16_t seqs[1] = {100};
        check_roundtrip(seqs, 1, "single");
    }
    {
        uint16_t seqs[3] = {100, 101, 102};
        check_roundtrip(seqs, 3, "consecutive");
    }
    {
        uint16_t seqs[3] = {100, 105, 110};
        check_roundtrip(seqs, 3, "sparse");
    }
    {
        uint16_t seqs[17];
        for (int i = 0; i < 17; i++) seqs[i] = (uint16_t)(200 + i);
        check_roundtrip(seqs, 17, "full-window");
    }
    {
        uint16_t seqs[2] = {100, 120};  /* span 20 > 17: two PID/BLP pairs */
        check_roundtrip(seqs, 2, "two-pairs");
    }
    {
        uint16_t seqs[4] = {65534, 65535, 0, 1};  /* 16-bit wrap */
        check_roundtrip(seqs, 4, "wraparound");
    }
    {
        uint16_t seqs[20];
        for (int i = 0; i < 20; i++) seqs[i] = (uint16_t)(300 + i * 3);
        check_roundtrip(seqs, 20, "multi-pair");
    }

    /* --- NACK invalid inputs --- */
    {
        uint8_t buf[64];
        uint16_t seqs[1] = {100}, back[8];
        check("nack build n==0 fails",
              resip_rtcp_build_nack(buf, sizeof(buf), 1, 2, seqs, 0) < 0);
        check("nack build NULL buf fails",
              resip_rtcp_build_nack(NULL, sizeof(buf), 1, 2, seqs, 1) < 0);
        check("nack build tiny cap fails",
              resip_rtcp_build_nack(buf, 8, 1, 2, seqs, 1) < 0);
        int len = resip_rtcp_build_nack(buf, sizeof(buf), 1, 2, seqs, 1);
        check("nack parse valid ok",
              resip_rtcp_parse_nack(buf, len, NULL, NULL, back, 8) == 1);
        buf[1] = 200;  /* corrupt PT 205 -> 200 */
        check("nack parse corrupt PT fails",
              resip_rtcp_parse_nack(buf, len, NULL, NULL, back, 8) < 0);
        buf[1] = 205;
        buf[0] = 0x82;  /* version 2, FMT 2 (not Generic NACK) */
        check("nack parse wrong FMT fails",
              resip_rtcp_parse_nack(buf, len, NULL, NULL, back, 8) < 0);
        buf[0] = 0x01;  /* version 0 */
        check("nack parse bad version fails",
              resip_rtcp_parse_nack(buf, len, NULL, NULL, back, 8) < 0);
        check("nack parse short fails",
              resip_rtcp_parse_nack(buf, 8, NULL, NULL, back, 8) < 0);
    }

    /* --- is_rtcp --- */
    {
        uint8_t rr[32];
        build_rr(rr, 0x11111111, 0x22222222, 10, 1234, 0xABCDEF01, 5678);
        check("is_rtcp RR true", resip_rtcp_is_rtcp(rr, 32) == 1);
        uint8_t rtp[12] = {0x80, 0x6F, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0};
        check("is_rtcp RTP false", resip_rtcp_is_rtcp(rtp, 12) == 0);
        uint8_t garbage[12] = {0};
        check("is_rtcp garbage false", resip_rtcp_is_rtcp(garbage, 12) == 0);
        check("is_rtcp short false", resip_rtcp_is_rtcp(rr, 4) == 0);
    }

    /* --- RR parse --- */
    {
        uint8_t rr[32];
        uint8_t frac = 0;
        uint32_t jit = 0, lsr = 0, dlsr = 0;
        build_rr(rr, 0x11111111, 0x22222222, 10, 1234, 0xABCDEF01, 5678);
        check("rr parse ok",
              resip_rtcp_parse_rr(rr, 32, 0x22222222, &frac, &jit, &lsr, &dlsr) == 0);
        check("rr fraction", frac == 10);
        check("rr jitter", jit == 1234);
        check("rr lsr", lsr == 0xABCDEF01);
        check("rr dlsr", dlsr == 5678);
        check("rr wrong ssrc fails",
              resip_rtcp_parse_rr(rr, 32, 0x99999999, NULL, NULL, NULL, NULL) < 0);
        rr[1] = 200;  /* SR instead of RR: same block layout after sender info — must NOT match as RR */
        check("rr SR without sender info fails",
              resip_rtcp_parse_rr(rr, 32, 0x22222222, NULL, NULL, NULL, NULL) < 0);
    }

    /* --- Adaptive Opus ladder --- */
    {
        resip_opus_adapt_t a;
        resip_opus_adapt_init(&a);
        check("adapt init level 2", a.level == 2);
        check("adapt init bitrate 32000", resip_opus_adapt_bitrate(&a) == 32000);
        check("adapt init loss 10", a.loss_perc == 10);
        /* First clean evaluation changes loss_perc (10->2) but not the level. */
        check("adapt clean#1 loss_perc drops", resip_opus_adapt(&a, 0.0, 50.0, 1) == 1);
        check("adapt clean#1 level stays 2", a.level == 2 && resip_opus_adapt_bitrate(&a) == 32000);
        /* Second consecutive clean evaluation -> one step up. */
        check("adapt clean#2 steps up", resip_opus_adapt(&a, 0.0, 50.0, 1) == 1);
        check("adapt now 48000", resip_opus_adapt_bitrate(&a) == 48000);
        check("adapt loss_perc floor 2", a.loss_perc == 2);
        /* Moderate loss -> one step down. */
        check("adapt loss 5% steps down", resip_opus_adapt(&a, 5.0, 100.0, 1) == 1);
        check("adapt now 32000", resip_opus_adapt_bitrate(&a) == 32000);
        /* Bad line -> two steps down. */
        check("adapt loss 15% drops two", resip_opus_adapt(&a, 15.0, 100.0, 1) == 1);
        check("adapt now 16000", resip_opus_adapt_bitrate(&a) == 16000);
        check("adapt loss_perc 15", a.loss_perc == 15);
        /* Floor: cannot go below level 0. */
        check("adapt floor stays", resip_opus_adapt(&a, 50.0, 900.0, 1) == 1);
        check("adapt still 16000", resip_opus_adapt_bitrate(&a) == 16000);
        check("adapt loss_perc cap 30", a.loss_perc == 30);
        /* Unknown loss -> no level change, loss_perc kept. */
        int before = a.loss_perc;
        check("adapt unknown loss no change",
              resip_opus_adapt(&a, -1.0, -1.0, 1) == 0 && a.loss_perc == before);
        /* RTT-only bad line. */
        resip_opus_adapt_init(&a);
        check("adapt rtt 900 drops two", resip_opus_adapt(&a, 0.5, 900.0, 1) == 1);
        check("adapt rtt level 0", resip_opus_adapt_bitrate(&a) == 16000);
    }

    /* --- RTX cache --- */
    {
        resip_rtx_t c;
        uint8_t out[1500];
        uint32_t ts = 0;
        resip_rtx_init(&c);
        uint8_t pl[10] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
        resip_rtx_store(&c, 100, 12345, pl, 10);
        check("rtx fetch hit", resip_rtx_fetch(&c, 100, &ts, out, sizeof(out)) == 10);
        check("rtx fetch ts", ts == 12345);
        check("rtx fetch payload", memcmp(out, pl, 10) == 0);
        check("rtx fetch miss", resip_rtx_fetch(&c, 101, &ts, out, sizeof(out)) < 0);
        check("rtx fetch tiny cap fails",
              resip_rtx_fetch(&c, 100, &ts, out, 5) < 0);
        /* Eviction: 65 stores, slot 0 reused by seq 64. */
        for (int i = 0; i < 65; i++)
            resip_rtx_store(&c, (uint16_t)i, (uint32_t)i, pl, 10);
        check("rtx evicted seq 0", resip_rtx_fetch(&c, 0, &ts, out, sizeof(out)) < 0);
        check("rtx seq 64 present", resip_rtx_fetch(&c, 64, &ts, out, sizeof(out)) == 10);
        /* Wrap: 65535 then 0 are distinct slots. */
        resip_rtx_store(&c, 65535, 999, pl, 10);
        resip_rtx_store(&c, 0, 1000, pl, 10);
        check("rtx wrap 65535", resip_rtx_fetch(&c, 65535, &ts, out, sizeof(out)) == 10 && ts == 999);
        check("rtx wrap 0", resip_rtx_fetch(&c, 0, &ts, out, sizeof(out)) == 10 && ts == 1000);
    }

    if (failures == 0) printf("rtcp_test: ALL PASSED\n");
    else printf("rtcp_test: %d FAILURES\n", failures);
    return failures == 0 ? 0 : 1;
}
