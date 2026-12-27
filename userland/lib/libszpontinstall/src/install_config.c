#include <SzpontInstall/install_config.h>
#include <string.h>
#include <SzpontSession/zone_catalog.h>
#ifndef LIVE_ROOT
#define LIVE_ROOT ""
#endif

const char *const install_languages[] = {"C.UTF-8", "en_US.UTF-8", "pl_PL.UTF-8", NULL};
const char *const install_keyboards[] = {"us", "pl", NULL};

install_config_t install_config_defaults(void) {
    return (install_config_t){"C.UTF-8", "us", "UTC", "szpontos"};
}

static bool supported(const char *value, size_t capacity, const char *const *choices) {
    if (!memchr(value, 0, capacity)) return false;
    for (; *choices; ++choices) if (!strcmp(value, *choices)) return true;
    return false;
}

const char *install_config_error(const install_config_t *c) {
    if (!c) return "Missing system configuration.";
    if (!supported(c->language, sizeof(c->language), install_languages)) return "Unsupported language.";
    if (!supported(c->keyboard, sizeof(c->keyboard), install_keyboards)) return "Unsupported XKB layout.";
    if (!memchr(c->timezone, 0, sizeof(c->timezone)) || !zone_available(LIVE_ROOT, c->timezone)) return "Unsupported time zone.";
    const char *invalid = "Use 1-63 ASCII letters or digits, with hyphens only inside the name.";
    const char *h = c->hostname;
    if (!*h || *h == '-' || !memchr(h, 0, sizeof(c->hostname))) return invalid;
    for (; *h; ++h)
        if (!(*h >= 'a' && *h <= 'z') && !(*h >= 'A' && *h <= 'Z') &&
            !(*h >= '0' && *h <= '9') && *h != '-') return invalid;
    return h[-1] == '-' ? invalid : NULL;
}
