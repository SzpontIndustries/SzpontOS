#ifndef SZPONTUI_TERMINAL_APPEARANCE_H
#define SZPONTUI_TERMINAL_APPEARANCE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct szpont_terminal_appearance {
    uint32_t background;
    uint32_t foreground;
    uint32_t cursor;
    uint32_t cursor_text;
};

void szpont_terminal_appearance_init(void);
int szpont_terminal_appearance_fd(void);
void szpont_terminal_appearance_read(struct szpont_terminal_appearance *colors);

#ifdef __cplusplus
}
#endif

#endif
