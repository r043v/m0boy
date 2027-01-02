/* The part of the PICO-8 API written in Lua, from its documented behaviour:
 * all() goes through a sequence in order, skips holes and stays correct when
 * the element just returned is deleted; foreach() calls a function on each of
 * those elements, which may yield. */
#include "p8_api.h"
#include <ctype.h>
#include <string.h>

/* One line each and no newline: compound operators and short forms end at the
 * end of a line, so none is used. */
static const char all_source[] =
    "function all(t) "
    "if t == nil then return function() end end "
    "if type(t) == \"string\" then "
    "local at = 0 "
    "return function() at = at + 1 if at <= #t then return sub(t, at, at) end end "
    "end "
    "local index, previous = 0, nil "
    "return function() "
    /* after a deletion the successor sits at the same index */
    "if index == 0 or t[index] == previous then index = index + 1 end "
    "while index <= #t and t[index] == nil do index = index + 1 end "
    "previous = t[index] "
    "return previous "
    "end "
    "end ";

static const char foreach_source[] =
    "function foreach(t, f) for item in all(t) do f(item) end end ";

static int names(const char *source, const char *word)
{
    const size_t size = strlen(word);
    for (const char *at = strstr(source, word); at; at = strstr(at + 1, word)) {
        const unsigned char before = at > source ? (unsigned char)at[-1] : ' ';
        const unsigned char after = (unsigned char)at[size];
        if (!isalnum(before) && before != '_' && !isalnum(after) && after != '_') return 1;
    }
    return 0;
}

int p8_api_prepend(const char *cart, char *source, size_t size)
{
    const int each = names(cart, "foreach");
    const int all = each || names(cart, "all");
    const char *part[4] = { all ? all_source : "", each ? foreach_source : "",
                            all ? "\n" : "", cart };
    size_t length = 0;
    for (int i = 0; i < 4; ++i) {
        const size_t more = strlen(part[i]);
        if (more >= size - length) return -1;
        memcpy(source + length, part[i], more);
        length += more;
    }
    source[length] = 0;
    return all;
}
