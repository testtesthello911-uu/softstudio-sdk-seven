// jbuf_test.c — unit test for the vendored jitter buffer (jbuf.c).
// Deterministic: a fake clock is passed in, no network, no threads.
// Exit 0 = ALL PASSED.
#include <stdio.h>
#include <string.h>
#include "jbuf.h"

static int failures = 0;
static void check(const char* what, int cond)
{
    printf("%s %s\n", cond ? "PASS" : "FAIL", what);
    if (!cond) ++failures;
}

// Put one 20 ms frame (payload = first byte = low byte of seq).
static int put(jbuf_t* j, double now, int seq, int ts)
{
    uint8_t pl[4] = {(uint8_t)seq, 0xAA, 0x55, (uint8_t)(seq >> 8)};
    return jb_put(j, now, (uint16_t)seq, (uint32_t)ts, 0, pl, sizeof(pl));
}

int main(void)
{
    jbuf_t j;
    uint8_t out[64];
    int len = 0;
    uint32_t ts = 0;
    jb_stats_t st;

    // --- 1. in-order put/pop ----------------------------------------
    jb_init(&j, 8000, 40, 200);
    jb_set_frame_ms(&j, 20);
    check("t1 put 100", put(&j, 0, 100, 0) == 1);
    check("t1 pop before target depth -> EMPTY", jb_pop(&j, 0, out, &len, &ts) == JB_EMPTY);
    put(&j, 20, 101, 160);
    put(&j, 40, 102, 320);
    put(&j, 60, 103, 480);
    check("t1 pop 100", jb_pop(&j, 80, out, &len, &ts) == JB_FRAME && out[0] == 100 && ts == 0);
    check("t1 pop 101", jb_pop(&j, 100, out, &len, &ts) == JB_FRAME && out[0] == 101);
    check("t1 pop 102", jb_pop(&j, 120, out, &len, &ts) == JB_FRAME && out[0] == 102);
    check("t1 pop 103", jb_pop(&j, 140, out, &len, &ts) == JB_FRAME && out[0] == 103);
    check("t1 pop after drain -> EMPTY", jb_pop(&j, 160, out, &len, &ts) == JB_EMPTY);

    // --- 2. reorder: 102, 100, 101 arrive out of order --------------
    jb_reset(&j);
    put(&j, 0, 102, 320);
    put(&j, 20, 100, 0);
    put(&j, 40, 101, 160);
    check("t2 pop 100 first", jb_pop(&j, 60, out, &len, &ts) == JB_FRAME && out[0] == 100);
    check("t2 pop 101 second", jb_pop(&j, 80, out, &len, &ts) == JB_FRAME && out[0] == 101);
    check("t2 pop 102 third", jb_pop(&j, 100, out, &len, &ts) == JB_FRAME && out[0] == 102);

    // --- 3. duplicate is dropped ------------------------------------
    jb_reset(&j);
    put(&j, 0, 100, 0);
    check("t3 duplicate put returns 0", put(&j, 20, 100, 0) == 0);
    jb_stats(&j, &st);
    check("t3 stats.dup == 1", st.dup == 1);

    // --- 4. loss: 102 never arrives -> JB_LOST, then 103 ------------
    jb_reset(&j);
    put(&j, 0, 100, 0);
    put(&j, 20, 101, 160);
    put(&j, 40, 103, 480);
    check("t4 pop 100", jb_pop(&j, 60, out, &len, &ts) == JB_FRAME && out[0] == 100);
    check("t4 pop 101", jb_pop(&j, 80, out, &len, &ts) == JB_FRAME && out[0] == 101);
    check("t4 pop 102 -> LOST", jb_pop(&j, 100, out, &len, &ts) == JB_LOST);
    // peek: the frame after the lost one is already there (Opus FEC source).
    {
        const uint8_t* pl = NULL;
        int plen = 0;
        check("t4 peek after LOST sees 103", jb_peek(&j, &pl, &plen) == 1 && plen == 4 && pl[0] == 103);
    }
    check("t4 pop 103", jb_pop(&j, 120, out, &len, &ts) == JB_FRAME && out[0] == 103);
    jb_stats(&j, &st);
    check("t4 stats.lost == 1", st.lost == 1);

    // --- 5. late packet (its turn already passed) is dropped --------
    check("t5 late put 99 returns 0", put(&j, 140, 99, 0) == 0);
    jb_stats(&j, &st);
    check("t5 stats.late == 1", st.late == 1);

    // --- 6. sequence wrap: 65534, 65535, 0, 1 -----------------------
    jb_reset(&j);
    put(&j, 0, 65534, 0);
    put(&j, 20, 65535, 160);
    put(&j, 40, 0, 320);
    put(&j, 60, 1, 480);
    check("t6 pop 65534", jb_pop(&j, 80, out, &len, &ts) == JB_FRAME && out[0] == (uint8_t)65534);
    check("t6 pop 65535", jb_pop(&j, 100, out, &len, &ts) == JB_FRAME && out[0] == (uint8_t)65535);
    check("t6 pop 0", jb_pop(&j, 120, out, &len, &ts) == JB_FRAME && out[0] == 0);
    check("t6 pop 1", jb_pop(&j, 140, out, &len, &ts) == JB_FRAME && out[0] == 1);

    // --- 7. jitter raises the target delay --------------------------
    jb_reset(&j);
    jb_init(&j, 8000, 40, 200);
    jb_set_frame_ms(&j, 20);
    // Steady arrivals first, then jittery ones (arrival times jump).
    put(&j, 0, 100, 0);
    put(&j, 20, 101, 160);
    put(&j, 70, 102, 320);   // 30 ms late
    put(&j, 80, 103, 480);   // 20 ms early relative to the last gap
    put(&j, 130, 104, 640);
    put(&j, 140, 105, 800);
    jb_stats(&j, &st);
    printf("info t7 jitter=%.2fms target=%dms\n", st.jitter_ms, st.target_ms);
    check("t7 jitter measured > 0", st.jitter_ms > 0.0);
    check("t7 target grew past the 40ms minimum", st.target_ms >= 40);

    // --- 8. oversize payload is rejected ----------------------------
    {
        uint8_t big[JB_MAXPL + 10];
        memset(big, 0, sizeof(big));
        jb_reset(&j);
        check("t8 oversize put returns 0", jb_put(&j, 0, 200, 0, 0, big, sizeof(big)) == 0);
    }

    // --- 9. brief underrun: stay playing, no target growth (attempt 13) ---
    jb_reset(&j);
    jb_init(&j, 8000, 40, 200);
    jb_set_frame_ms(&j, 20);
    put(&j, 0, 100, 0);
    put(&j, 20, 101, 160);
    put(&j, 40, 102, 320);
    check("t9 pop 100", jb_pop(&j, 60, out, &len, &ts) == JB_FRAME && out[0] == 100);
    check("t9 pop 101", jb_pop(&j, 80, out, &len, &ts) == JB_FRAME && out[0] == 101);
    check("t9 pop 102", jb_pop(&j, 100, out, &len, &ts) == JB_FRAME && out[0] == 102);
    check("t9 drain -> EMPTY", jb_pop(&j, 120, out, &len, &ts) == JB_EMPTY);
    jb_stats(&j, &st);
    check("t9 underruns == 1", st.underruns == 1);
    check("t9 target did NOT grow on a brief underrun", st.target_ms == 40);
    put(&j, 140, 103, 1120);  /* ts tracks the fake clock (transit 0) */
    check("t9 next frame plays immediately (no re-prebuffer)", jb_pop(&j, 160, out, &len, &ts) == JB_FRAME && out[0] == 103);

    // --- 10. sustained stall (10 empty pops) DOES re-prebuffer, still no growth ---
    jb_reset(&j);
    jb_init(&j, 8000, 40, 200);
    jb_set_frame_ms(&j, 20);
    put(&j, 0, 100, 0);
    put(&j, 20, 101, 160);
    put(&j, 40, 102, 320);
    check("t10 pop 100", jb_pop(&j, 60, out, &len, &ts) == JB_FRAME && out[0] == 100);
    check("t10 pop 101", jb_pop(&j, 80, out, &len, &ts) == JB_FRAME && out[0] == 101);
    check("t10 pop 102", jb_pop(&j, 100, out, &len, &ts) == JB_FRAME && out[0] == 102);
    {
        int allEmpty = 1;
        for (int i = 0; i < 10; ++i)
            if (jb_pop(&j, 120 + i * 20, out, &len, &ts) != JB_EMPTY) allEmpty = 0;
        check("t10 10 empty pops all EMPTY", allEmpty);
    }
    put(&j, 320, 103, 2560);  /* ts tracks the fake clock (transit 0) so the stall is not misread as jitter */
    check("t10 after stall: 1 frame is NOT enough (prebuffering)", jb_pop(&j, 340, out, &len, &ts) == JB_EMPTY);
    put(&j, 360, 104, 2720);
    check("t10 after stall: 2 frames resume playout", jb_pop(&j, 380, out, &len, &ts) == JB_FRAME && out[0] == 103);
    jb_stats(&j, &st);
    check("t10 target did NOT grow on a sustained stall either", st.target_ms == 40);

    // --- 11. underrun counted once per episode, not per empty pop ---
    jb_reset(&j);
    jb_init(&j, 8000, 40, 200);
    jb_set_frame_ms(&j, 20);
    put(&j, 0, 100, 0);
    put(&j, 20, 101, 160);
    put(&j, 40, 102, 320);
    check("t11 pop 100", jb_pop(&j, 60, out, &len, &ts) == JB_FRAME && out[0] == 100);
    check("t11 pop 101", jb_pop(&j, 80, out, &len, &ts) == JB_FRAME && out[0] == 101);
    check("t11 pop 102", jb_pop(&j, 100, out, &len, &ts) == JB_FRAME && out[0] == 102);
    check("t11 empty 1", jb_pop(&j, 120, out, &len, &ts) == JB_EMPTY);
    check("t11 empty 2", jb_pop(&j, 140, out, &len, &ts) == JB_EMPTY);
    check("t11 empty 3", jb_pop(&j, 160, out, &len, &ts) == JB_EMPTY);
    jb_stats(&j, &st);
    check("t11 3 empty pops = 1 underrun", st.underruns == 1);
    put(&j, 180, 103, 480);
    check("t11 resume 103", jb_pop(&j, 200, out, &len, &ts) == JB_FRAME && out[0] == 103);
    check("t11 empty again", jb_pop(&j, 220, out, &len, &ts) == JB_EMPTY);
    jb_stats(&j, &st);
    check("t11 second episode = 2 underruns", st.underruns == 2);

    printf(failures == 0 ? "ALL PASSED\n" : "FAILURES: %d\n", failures);
    return failures == 0 ? 0 : 1;
}
