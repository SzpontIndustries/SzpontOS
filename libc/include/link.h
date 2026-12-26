#ifndef SZPONT_LINK_H
#define SZPONT_LINK_H
#include <elf.h>
#include <stddef.h>
#define ElfW(type) Elf64_##type

struct dl_phdr_info {
    uintptr_t dlpi_addr;
    const char *dlpi_name;
    const Elf64_Phdr *dlpi_phdr;
    uint16_t dlpi_phnum;
    unsigned long long dlpi_adds, dlpi_subs;
    size_t dlpi_tls_modid;
    void *dlpi_tls_data;
};

#ifdef __cplusplus
extern "C" {
#endif
int dl_iterate_phdr(int (*callback)(struct dl_phdr_info *, size_t, void *), void *data);
#ifdef __cplusplus
}
#endif
#endif
