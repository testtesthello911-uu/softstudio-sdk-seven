// DTMF RFC 2833 / RFC 4733 packet logic — see resipsip_dtmf.h.
// Fresh code (SDK 7 Wave 2); behaviour pattern follows SDK 6
// JainDtmf.java, written anew in C. No dependencies.
#include "resipsip_dtmf.h"

int resip_dtmf_event_code(char digit)
{
    if (digit >= '0' && digit <= '9') return digit - '0';
    if (digit == '*') return 10;
    if (digit == '#') return 11;
    if (digit >= 'A' && digit <= 'D') return 12 + (digit - 'A');
    if (digit >= 'a' && digit <= 'd') return 12 + (digit - 'a');
    return -1;
}

char resip_dtmf_digit_for_event(int event)
{
    if (event >= 0 && event <= 9) return (char)('0' + event);
    if (event == 10) return '*';
    if (event == 11) return '#';
    if (event >= 12 && event <= 15) return (char)('A' + event - 12);
    return '?';
}

int resip_dtmf_is_digit(char digit)
{
    return resip_dtmf_event_code(digit) >= 0;
}

int resip_dtmf_build_payload(char digit, int end, int duration_ms,
                             uint8_t out4[4])
{
    int event, duration;
    if (!out4) return -1;
    event = resip_dtmf_event_code(digit);
    if (event < 0) return -1;
    if (duration_ms < 0) duration_ms = 0;
    duration = duration_ms * 8;  /* ms -> 8 kHz timestamp units */
    if (duration > 0xFFFF) duration = 0xFFFF;
    out4[0] = (uint8_t)event;
    out4[1] = (uint8_t)((end ? 0x80 : 0x00) | 10);  /* volume 10 */
    out4[2] = (uint8_t)((duration >> 8) & 0xFF);
    out4[3] = (uint8_t)(duration & 0xFF);
    return 0;
}

char resip_dtmf_parse_payload(const uint8_t* pl, int len)
{
    if (!pl || len < 4) return '?';
    return resip_dtmf_digit_for_event(pl[0] & 0xFF);
}

int resip_dtmf_is_end(const uint8_t* pl, int len)
{
    if (!pl || len < 2) return 0;
    return (pl[1] & 0x80) != 0;
}

int resip_dtmf_duration_ms(const uint8_t* pl, int len)
{
    int duration;
    if (!pl || len < 4) return 0;
    duration = ((pl[2] & 0xFF) << 8) | (pl[3] & 0xFF);
    return duration / 8;
}

void resip_dtmf_sender_init(resip_dtmf_sender_t* s)
{
    if (!s) return;
    s->digit = 0;
    s->duration_ms = RESIP_DTMF_DEFAULT_DURATION_MS;
    s->elapsed_ms = 0;
    s->end_sent = 0;
    s->active = 0;
    s->ts_base_set = 0;
}

int resip_dtmf_sender_start(resip_dtmf_sender_t* s, char digit,
                            int duration_ms)
{
    if (!s) return -1;
    if (resip_dtmf_event_code(digit) < 0) return -1;
    s->digit = digit;
    s->duration_ms = duration_ms > 0 ? duration_ms
                                     : RESIP_DTMF_DEFAULT_DURATION_MS;
    s->elapsed_ms = 0;
    s->end_sent = 0;
    s->active = 1;
    s->ts_base_set = 0;
    return 0;
}

int resip_dtmf_sender_next(resip_dtmf_sender_t* s, uint8_t out4[4],
                           int* duration_ms_out, int* is_end_out)
{
    int end, dur;
    if (!s || !s->active || !out4) return 0;
    end = s->elapsed_ms >= s->duration_ms;
    /* End packets carry the full tone duration (not the overshot
     * tick value — the 20 ms tick can pass the duration by < 20 ms). */
    dur = end ? s->duration_ms : s->elapsed_ms;
    if (resip_dtmf_build_payload(s->digit, end, dur, out4) != 0)
    {
        s->active = 0;
        return 0;
    }
    if (duration_ms_out) *duration_ms_out = dur;
    if (is_end_out) *is_end_out = end;
    if (end)
    {
        s->end_sent++;
        if (s->end_sent >= RESIP_DTMF_END_REDUNDANCY) s->active = 0;
    }
    else
    {
        s->elapsed_ms += RESIP_DTMF_TICK_MS;
    }
    return 1;
}

void resip_dtmf_rx_init(resip_dtmf_rx_t* s)
{
    if (!s) return;
    s->last_digit = 0;
    s->armed = 0;
}

int resip_dtmf_rx_feed(resip_dtmf_rx_t* s, const uint8_t* pl, int len,
                       char* digit_out)
{
    char digit;
    int end;
    if (!s) return 0;
    digit = resip_dtmf_parse_payload(pl, len);
    if (digit == '?') return 0;  /* short payload / event 16..255 */
    end = resip_dtmf_is_end(pl, len);
    if (!end)
    {
        /* Start/update (re)arms this digit's tone. */
        s->last_digit = digit;
        s->armed = 1;
        return 0;
    }
    /* End packet: fire once per tone. A different digit than the
     * last fired one fires even without a start (some senders
     * send updates rarely); the same digit fires only when armed. */
    if (digit != s->last_digit)
    {
        s->last_digit = digit;
        s->armed = 0;
        if (digit_out) *digit_out = digit;
        return 1;
    }
    if (!s->armed) return 0;  /* redundant end x2/x3 of this tone */
    s->armed = 0;
    if (digit_out) *digit_out = digit;
    return 1;
}
