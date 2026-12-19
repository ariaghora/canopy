/* canopy runtime: CPython codec & charmap tables (isolated for dead-stripping). */
#include "rt.h"
#include "codec_tables.h"
#include "rt_internal.h"

bool rt_codec_lookup(const char *norm, int *kind_out, int *arg_out, const char **name_out)
{
    size_t lo = 0, hi = RT_CODEC_KEYS_N;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        int c = strcmp(rt_codec_keys[mid].key, norm);
        if (c == 0) {
            const rt_codec_info *ci = &rt_codecs[rt_codec_keys[mid].codec];
            *kind_out = ci->kind;
            *arg_out = ci->arg;
            *name_out = ci->name;
            return true;
        }
        if (c < 0) lo = mid + 1; else hi = mid;
    }
    return false;
}

uint32_t rt_codec_cm_char(int arg, unsigned char b)
{
    size_t off = (size_t)(arg >> 1);
    if (arg & 1) return b < 0x80 ? b : rt_cm_tab[off + (size_t)(b - 0x80)];
    return rt_cm_tab[off + b];
}

