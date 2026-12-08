// dtmf_test.c — host unit test for resipsip_dtmf.c (Wave 2, W2 §4/§7 T6).
// Payload round-trip for all 16 digits, sender start->update->end x3,
// receiver fire-once dedupe (end x3 fires once, "11" fires twice),
// edge cases (short payload, event 16+, invalid digit).
// Pure C, no deps. Exit 0 = ALL PASSED.
#include <stdio.h>
#include <string.h>

#include "resipsip_dtmf.h"

static int failures = 0;
static void check(const char* what, int cond)
{
    printf("%s %s\n", cond ? "PASS" : "FAIL", what);
    if (!cond) ++failures;
}

int main(void)
{
    /* --- event codes / digits --- */
    {
        const char* digits = "0123456789*#ABCDabcd";
        int i;
        check("event 0", resip_dtmf_event_code('0') == 0);
        check("event 9", resip_dtmf_event_code('9') == 9);
        check("event *", resip_dtmf_event_code('*') == 10);
        check("event #", resip_dtmf_event_code('#') == 11);
        check("event A", resip_dtmf_event_code('A') == 12);
        check("event D", resip_dtmf_event_code('D') == 15);
        check("event a lowercase", resip_dtmf_event_code('a') == 12);
        check("event d lowercase", resip_dtmf_event_code('d') == 15);
        check("event invalid x", resip_dtmf_event_code('x') == -1);
        check("event invalid E", resip_dtmf_event_code('E') == -1);
        check("digit 0", resip_dtmf_digit_for_event(0) == '0');
        check("digit 10", resip_dtmf_digit_for_event(10) == '*');
        check("digit 11", resip_dtmf_digit_for_event(11) == '#');
        check("digit 15", resip_dtmf_digit_for_event(15) == 'D');
        check("digit 16 invalid", resip_dtmf_digit_for_event(16) == '?');
        check("digit 255 invalid", resip_dtmf_digit_for_event(255) == '?');
        check("is_digit 5", resip_dtmf_is_digit('5') == 1);
        check("is_digit x false", resip_dtmf_is_digit('x') == 0);
        for (i = 0; digits[i]; i++)
            check("roundtrip digit<->event", resip_dtmf_digit_for_event(resip_dtmf_event_code(digits[i])) == (digits[i] >= 'a' ? (char)(digits[i] - 'a' + 'A') : digits[i]));
    }

    /* --- payload build/parse round-trip, all 16 digits --- */
    {
        const char* digits = "0123456789*#ABCD";
        int i, ok = 1;
        for (i = 0; digits[i]; i++)
        {
            uint8_t pl[4];
            if (resip_dtmf_build_payload(digits[i], 0, 250, pl) != 0) ok = 0;
            if (resip_dtmf_parse_payload(pl, 4) != digits[i]) ok = 0;
            if (resip_dtmf_is_end(pl, 4) != 0) ok = 0;
            if (resip_dtmf_duration_ms(pl, 4) != 250) ok = 0;
            /* Volume byte: end bit clear, volume 10. */
            if (pl[1] != 10) ok = 0;
            /* Duration units: 250 ms * 8 = 2000 = 0x07D0. */
            if (pl[2] != 0x07 || pl[3] != 0xD0) ok = 0;
            if (resip_dtmf_build_payload(digits[i], 1, 250, pl) != 0) ok = 0;
            if (resip_dtmf_is_end(pl, 4) != 1) ok = 0;
            if ((pl[1] & 0x7F) != 10) ok = 0;  /* volume kept with end bit */
        }
        check("payload roundtrip 16 digits", ok);
        check("payload invalid digit fails",
              resip_dtmf_build_payload('x', 0, 250, (uint8_t[4]){0}) != 0);
        check("payload NULL out fails",
              resip_dtmf_build_payload('1', 0, 250, NULL) != 0);
        check("parse short payload ?", resip_dtmf_parse_payload((uint8_t[]){1, 2}, 2) == '?');
        check("parse NULL ?", resip_dtmf_parse_payload(NULL, 4) == '?');
        check("parse event 16 ?", resip_dtmf_parse_payload((uint8_t[]){16, 0x80, 0, 0}, 4) == '?');
        check("is_end short 0", resip_dtmf_is_end((uint8_t[]){0}, 1) == 0);
        check("duration short 0", resip_dtmf_duration_ms((uint8_t[]){0, 0}, 2) == 0);
        check("duration 100ms", resip_dtmf_duration_ms((uint8_t[]){0, 0, 0x03, 0x20}, 4) == 100);
    }

    /* --- sender state machine: start -> update -> end x3 --- */
    {
        resip_dtmf_sender_t s;
        uint8_t pl[4];
        int dur = -1, end = -1, n = 0, ends = 0, last_dur = -1;
        int saw_start = 0, monotonic = 1;
        resip_dtmf_sender_init(&s);
        check("sender start ok", resip_dtmf_sender_start(&s, '5', 250) == 0);
        check("sender invalid digit fails",
              resip_dtmf_sender_start(&s, 'x', 250) != 0);
        resip_dtmf_sender_start(&s, '5', 250);  /* restart after the failed call */
        while (resip_dtmf_sender_next(&s, pl, &dur, &end))
        {
            n++;
            if (dur < last_dur) monotonic = 0;
            last_dur = dur;
            if (n == 1 && dur == 0 && !end) saw_start = 1;
            if (end) ends++;
            if (resip_dtmf_parse_payload(pl, 4) != '5') monotonic = 0;
            if (n > 40) break;  /* runaway guard */
        }
        /* 250 ms / 20 ms ticks = 13 update/start packets (0..240 ms)
         * + 3 end packets = 16 packets total. */
        check("sender packet count 16", n == 16);
        check("sender first is start dur 0", saw_start == 1);
        check("sender end x3", ends == 3);
        check("sender durations monotonic", monotonic == 1);
        check("sender last duration 250 (full tone)", last_dur == 250);
        check("sender done after end x3", s.active == 0);
        check("sender next after done 0",
              resip_dtmf_sender_next(&s, pl, &dur, &end) == 0);
        /* Default duration (<= 0 -> 250 ms): same 16 packets. */
        resip_dtmf_sender_start(&s, '#', 0);
        n = 0;
        while (resip_dtmf_sender_next(&s, pl, &dur, &end)) { n++; if (n > 40) break; }
        check("sender default duration 250ms -> 16 pkts", n == 16);
        /* Short tone: 100 ms -> 5 start/update (0..80) + 3 end = 8. */
        resip_dtmf_sender_start(&s, '1', 100);
        n = 0; ends = 0;
        while (resip_dtmf_sender_next(&s, pl, &dur, &end)) { n++; if (end) ends++; if (n > 40) break; }
        check("sender 100ms -> 8 pkts, end x3", n == 8 && ends == 3);
    }

    /* --- receiver: fire once per tone --- */
    {
        resip_dtmf_rx_t rx;
        uint8_t start[4], endp[4], other[4];
        char d = 0;
        int fires = 0, i;
        resip_dtmf_rx_init(&rx);
        resip_dtmf_build_payload('3', 0, 0, start);
        resip_dtmf_build_payload('3', 1, 2000, endp);
        /* Start alone never fires. */
        check("rx start no fire", resip_dtmf_rx_feed(&rx, start, 4, &d) == 0);
        check("rx update no fire", resip_dtmf_rx_feed(&rx, start, 4, &d) == 0);
        /* End x3 fires exactly once. */
        for (i = 0; i < 3; i++)
            if (resip_dtmf_rx_feed(&rx, endp, 4, &d)) { fires++; check("rx fired digit 3", d == '3'); }
        check("rx end x3 fires once", fires == 1);
        /* Same digit again without a start: no second fire. */
        check("rx duplicate end no fire", resip_dtmf_rx_feed(&rx, endp, 4, &d) == 0);
        /* Repeated digit "33": tone 2's start re-arms, its end fires. */
        resip_dtmf_rx_feed(&rx, start, 4, &d);
        check("rx second tone fires", resip_dtmf_rx_feed(&rx, endp, 4, &d) == 1 && d == '3');
        /* Different digit's end fires even without a start. */
        resip_dtmf_build_payload('7', 1, 2000, other);
        check("rx different digit end fires", resip_dtmf_rx_feed(&rx, other, 4, &d) == 1 && d == '7');
        /* Invalid payloads never fire. */
        check("rx short no fire", resip_dtmf_rx_feed(&rx, (uint8_t[]){1, 0x80}, 2, &d) == 0);
        check("rx event 16 no fire", resip_dtmf_rx_feed(&rx, (uint8_t[]){16, 0x80, 0, 0}, 4, &d) == 0);
        check("rx NULL no fire", resip_dtmf_rx_feed(&rx, NULL, 4, &d) == 0);
    }

    /* --- end-to-end in miniature: sender packets -> receiver --- */
    {
        resip_dtmf_sender_t s;
        resip_dtmf_rx_t rx;
        uint8_t pl[4];
        int dur, end, fires = 0;
        char d = 0;
        const char* seq = "123#*";
        int i;
        resip_dtmf_rx_init(&rx);
        for (i = 0; seq[i]; i++)
        {
            resip_dtmf_sender_init(&s);
            resip_dtmf_sender_start(&s, seq[i], 250);
            while (resip_dtmf_sender_next(&s, pl, &dur, &end))
                if (resip_dtmf_rx_feed(&rx, pl, 4, &d)) { fires++; if (d != seq[i]) fires = -99; }
        }
        check("mini e2e 5/5 digits once each", fires == 5);
    }

    if (failures == 0) printf("dtmf_test: ALL PASSED\n");
    else printf("dtmf_test: %d FAILURES\n", failures);
    return failures == 0 ? 0 : 1;
}
