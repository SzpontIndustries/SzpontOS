#ifndef SZPONTOS_DRIVERS_FRAMEBUFFER_H
#define SZPONTOS_DRIVERS_FRAMEBUFFER_H

#include <kernel/types.h>
#include <limine.h>

#define FB_COLOR_BLACK 0x00151828
#define FB_COLOR_DARK_BLUE 0x001e2337
#define FB_COLOR_RED 0x00ff5370
#define FB_COLOR_GREEN 0x00c3e88d
#define FB_COLOR_YELLOW 0x00ffcb6b
#define FB_COLOR_BLUE 0x0082aaff
#define FB_COLOR_MAGENTA 0x00c792ea
#define FB_COLOR_CYAN 0x0089ddff
#define FB_COLOR_WHITE 0x00ffffff
#define FB_COLOR_GRAY 0x00717cb4
#define FB_COLOR_BG 0x000f111a

void framebuffer_init(struct limine_framebuffer *fb);
void framebuffer_init_backbuffer(void);
void framebuffer_takeover(uint32_t *pixels, size_t width, size_t height, size_t pitch);
bool framebuffer_is_available(void);

void fb_clear(uint32_t color);
void fb_put_pixel(size_t x, size_t y, uint32_t color);
void fb_fill_rect(size_t x, size_t y, size_t w, size_t h, uint32_t color);

void fb_console_set_color(uint32_t fg, uint32_t bg);
void fb_console_putc(char c);
void fb_console_puts(const char *str);
void fb_console_write(const char *buf, size_t len);
void fb_console_clear(void);
void fb_flush(void);
void fb_draw_panic_image(void);

size_t fb_get_width(void);
size_t fb_get_height(void);
size_t fb_get_cols(void);
size_t fb_get_rows(void);
size_t fb_get_pitch(void);
uint32_t fb_get_bpp(void);
uint32_t *fb_get_fb_ptr(void);
uint32_t *fb_get_backbuffer_ptr(void);
struct limine_framebuffer *fb_get_limine(void);

void fb_set_graphics_mode(bool enabled);
bool fb_is_graphics_mode(void);
void fb_blit_from_buffer(const uint32_t *src, size_t src_pitch_pixels, size_t dst_x, size_t dst_y, size_t w, size_t h);

#endif /* SZPONTOS_DRIVERS_FRAMEBUFFER_H */
