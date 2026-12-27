#ifndef INSTALL_GPT_H
#define INSTALL_GPT_H

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint64_t root_mib; /* zero selects the legacy 8192 MiB default */
    bool use_all, separate_home, bios;
} layout_options_t;

/* Logical LBAs with exclusive ends. ESP ends at root_start. */
typedef struct {
    uint64_t sector, total, usable_start, usable_end, esp_start, root_start, root_end, home_end; /* home starts at root_end; zero end means absent */
    layout_options_t options;
} layout_t;

enum { INSTALL_GPT_MAX = 3 * 4096 + 2 * 128 * 128 };

/* NULL on success, diagnostic on failure. Output is unchanged on error. */
bool install_parse_root(const char *value, layout_options_t *options);
const char *install_plan_layout(uint64_t sector, uint64_t total, layout_options_t options, layout_t *plan);
bool install_layout_valid(layout_t plan);
const char *install_layout(uint64_t sector, uint64_t total, layout_t *plan);
const char *install_gpt_validate(layout_t plan, const uint8_t *buffer, size_t capacity);

/* Concatenate [0,usable_start) and [usable_end,total) in disk order.
 * entropy follows getentropy: fill the entire request or return an error. */
const char *install_gpt(layout_t plan, uint8_t *out, size_t capacity,
                        int (*entropy)(void *, size_t));

#ifdef __cplusplus
}
#endif
#endif
