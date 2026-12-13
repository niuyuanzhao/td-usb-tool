/* The answer disk's small pure parts, host-tested: the NVS form of a set's values, the text encoding of answer
 * replies and arguments, and the lines of `answer show`. main/profiles.c binds them to NVS and the card. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "td_answer.h"

#define ANSWER_REPLY_MAX 159U        /* bytes in one reply line, as every channel carries it */
#define ANSWER_VALUES_BLOB_MAX 2600U /* the stored form of a full td_answer_values_t, with its header */

/* The NVS key holding a set's values (namespace "tdanswer"): 'v' and 8 hex digits of a hash of the set id, within
 * NVS's 15-character key limit. Two ids may share a key; the stored form names its set, so values stored for
 * another set are never used (answer_values_decode). */
void answer_values_key(const char *set_id, char key[16]);

/* The stored form: "#<set id>\n", then "key=value\n" per value. Values hold no control characters (the td_answer
 * rules), so a value ends at its newline. encode returns the length, or 0 if out is too small. */
size_t answer_values_encode(const char *set_id, const td_answer_values_t *v, char *out, size_t n);
/* Fill v from a stored form. false, with v empty, when it belongs to another set or is malformed. */
bool answer_values_decode(const char *set_id, const char *blob, size_t len, td_answer_values_t *v);
/* Add or replace key's value; an empty value removes it (the variable falls back to its default). false when the
 * key or value is too long or every slot is taken. */
bool answer_values_put(td_answer_values_t *v, const char *key, const char *value);
/* key's stored value, or NULL. */
const char *answer_values_get(const td_answer_values_t *v, const char *key);

/* Free text in replies and arguments: every byte as itself, except ' ' written as '|' and '%', '|' and control
 * bytes written as %XX; UTF-8 passes unchanged. decode also takes %XX for any byte. Both return false if out is too
 * small; decode also on a malformed %. */
bool answer_text_encode(const char *in, char *out, size_t n);
bool answer_text_decode(const char *in, char *out, size_t n);

/* The reply lines of `answer show`, each at most ANSWER_REPLY_MAX bytes, handed to line(ctx, text) in order:
 *   answer set=<id> label=<label> vars=<n> files=<n>
 *   answer name=<text>    answer image=<id> (empty: none)    answer target=<text>    answer destructive=<text>
 *   answer var=<key> kind=<text|secret|choice> required=<0|1> set=<0|1> max=<n>     (max: longest value, bytes)
 *   answer var=<key> kind=number required=<0|1> set=<0|1> min=<n> max=<n>          (the numeric bounds)
 *   answer var=<key> label=<text>, then chars=, default=, value= and one choice= per choice where they apply (a
 *   number has no chars= line; its default= and value= are digits)
 * Text too long for one line goes on in the next with "+=" (answer name+=...), never splitting an escape or a UTF-8
 * character. A secret's default and value are never written; set=1 says that a value is stored. */
void answer_show_lines(const char *set_id, const td_answer_set_t *s, const td_answer_values_t *v,
                       void (*line)(void *ctx, const char *text), void *ctx);
