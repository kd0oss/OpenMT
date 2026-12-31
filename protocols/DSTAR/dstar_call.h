/*
 * dstar_call.h
 *
 * Reads the rpt1Call and rpt2Call settings into the form D-Star uses on the air.
 */
#ifndef DSTAR_CALL_H
#define DSTAR_CALL_H

#include <ctype.h>
#include <stdbool.h>
#include <string.h>

/*
 * dstarRepeaterCall()
 *
 * Turns a repeater call as it was typed ("KD0OSS A", "KD0OSS  A ", "kd0oss a") into the 8 characters
 * of a D-Star header: the callsign filled up with spaces to 7 characters, then the module letter.
 * A received header is compared with this text, so a space too many in the setting would otherwise
 * make the station ignore every call.  Text without a space in it ("DIRECT", or a 7 character
 * callsign with its module) only loses what does not belong to it.
 *
 * Parameters:
 *   text - The setting; anything that is not a printable ASCII character counts as a space.
 *   call - Receives the call, at most 8 characters and a zero byte.
 *
 * Returns: nothing.
 */
static inline void dstarRepeaterCall(const char* text, char call[9])
{
    char   word[9]  = "";
    size_t n        = 0U;
    char   module   = '\0';
    bool   gap      = false;

    for (; *text != '\0'; text++)
    {
        unsigned char c = (unsigned char)*text;

        if (c <= 0x20U || c >= 0x7FU)
        {
            gap = (n > 0U);
            continue;
        }
        if (gap)
            module = (char)toupper(c);
        else if (n < 8U)
            word[n++] = (char)toupper(c);
    }

    memset(call, 0x00, 9U);
    memcpy(call, word, n);
    if (module != '\0')
    {
        memset(call + (n < 7U ? n : 7U), ' ', 7U - (n < 7U ? n : 7U));
        call[7] = module;
    }
}

#endif
