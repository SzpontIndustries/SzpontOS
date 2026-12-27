/* In-memory GPT for the default SzpontOS UEFI installation profile. */
#include <SzpontInstall/install_gpt.h>
#include <string.h>
#include "install_bios.h"
#include "../../../../limine-bin/limine-bios-hdd.h"

enum { HEADER_SIZE = 92, ENTRY_SIZE = 128, ENTRIES = 128, TABLE_SIZE = ENTRIES * ENTRY_SIZE };

const char *install_layout(uint64_t sector, uint64_t total, layout_t *plan) {
    return install_plan_layout(sector, total, (layout_options_t){0}, plan);
}

bool install_parse_root(const char *value, layout_options_t *options) {
    if (!value || !*value || !options) return false;
    bool all = !strcmp(value, "max");
    uint64_t size = 0;
    if (!all) {
        for (; *value; ++value) {
            unsigned digit = *value - '0';
            if (digit > 9 || size > (UINT32_MAX - digit) / 10) return false;
            size = size * 10 + digit;
        }
        if (!size) return false;
    }
    options->root_mib = size;
    options->use_all = all;
    return true;
}

const char *install_plan_layout(uint64_t sector, uint64_t total, layout_options_t options, layout_t *plan) {
    if (sector != 512 && sector != 4096) return "unsupported logical sector size";
    if (options.bios && sector != 512) return "BIOS boot requires 512-byte sectors";
    if (!plan || total > UINT64_MAX / sector) return "invalid disk geometry";
    uint64_t mib = 1024 * 1024 / sector;
    uint64_t copy = 1 + TABLE_SIZE / sector;
    uint64_t root = mib + 512 * mib;
    if (total < root + copy) return "insufficient capacity for ESP and backup GPT";
    uint64_t available = (total - copy - root) / mib;
    if (options.use_all && (options.root_mib || options.separate_home))
        return "Choose a root size in MiB to leave space for /home.";
    uint64_t size = options.use_all ? available : options.root_mib ? options.root_mib : 8192;
    if (size < 512 || size > available || size > UINT32_MAX / 256)
        return "Root must fit on disk and be 512 MiB to 16777215 MiB.";
    uint64_t home = options.separate_home ? available - size : 0;
    if (options.separate_home && (home < 128 || home > UINT32_MAX / 256))
        return "Leave 128 MiB to 16777215 MiB for /home.";
    uint64_t end = root + size * mib;
    *plan = (layout_t){.sector = sector, .total = total, .usable_start = 1 + copy,
                       .usable_end = total - copy, .esp_start = mib, .root_start = root, .root_end = end,
                       .home_end = home ? end + home * mib : 0, .options = options};
    return NULL;
}

static void le32(uint8_t *p, uint32_t value) {
    for (unsigned i = 0; i < 4; i++) p[i] = (uint8_t)(value >> (8 * i));
}

static void le64(uint8_t *p, uint64_t value) {
    le32(p, (uint32_t)value);
    le32(p + 4, value >> 32);
}

enum { STAGE2_BYTES = sizeof(binary_limine_hdd_bin_data) - 512,
       STAGE2_SECTORS = (STAGE2_BYTES + 511) / 512 };
_Static_assert(STAGE2_SECTORS > 1 && BIOS_START + STAGE2_SECTORS <= BIOS_RESERVED,
               "Limine stage 2 must fit the FAT32 reservation");

void install_bios_stage2(uint8_t *esp) {
    memcpy(esp + BIOS_START * 512, binary_limine_hdd_bin_data + 512, STAGE2_BYTES);
}

static void bios_mbr(uint8_t *mbr, layout_t p) {
    /* Limine bios-install ABI: two 16-bit lengths followed by absolute
     * byte offsets. Leave the disk signature and protective entry intact. */
    uint64_t start = (p.esp_start + BIOS_START) * 512;
    uint32_t first = ((STAGE2_SECTORS + 1) / 2) * 512;
    uint32_t second = (STAGE2_SECTORS / 2) * 512;
    memcpy(mbr, binary_limine_hdd_bin_data, 0x1a4);
    le32(mbr + 0x1a4, first | (second << 16));
    le64(mbr + 0x1a8, start);
    le64(mbr + 0x1b0, start + first);
}

static uint32_t crc32(const uint8_t *p, size_t length) {
    uint32_t crc = UINT32_MAX;
    while (length--) {
        crc ^= *p++;
        for (unsigned i = 0; i < 8; i++)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320U : 0);
    }
    return ~crc;
}

/* All reserved fields, CRC slots and UTF-16LE high bytes start zeroed. */
static void entry(uint8_t *e, const uint8_t *type, const uint8_t *id,
                  uint64_t start, uint64_t end, const char *ascii) {
    memcpy(e, type, 16);
    memcpy(e + 16, id, 16);
    le64(e + 32, start);
    le64(e + 40, end - 1);
    for (size_t i = 0; i < 36 && ascii[i]; i++) e[56 + i * 2] = ascii[i];
}

static void header(uint8_t *h, const layout_t *p, const uint8_t *id, uint32_t table_crc, int backup) {
    memcpy(h, "EFI PART", 8);
    le32(h + 8, 0x00010000);
    le32(h + 12, HEADER_SIZE);
    le64(h + 24, backup ? p->total - 1 : 1);
    le64(h + 32, backup ? 1 : p->total - 1);
    le64(h + 40, p->usable_start);
    le64(h + 48, p->usable_end - 1);
    memcpy(h + 56, id, 16);
    le64(h + 72, backup ? p->usable_end : 2);
    le32(h + 80, ENTRIES);
    le32(h + 84, ENTRY_SIZE);
    le32(h + 88, table_crc);
    le32(h + 16, crc32(h, HEADER_SIZE));
}

bool install_layout_valid(layout_t p) {
    layout_t expected;
    return !install_plan_layout(p.sector, p.total, p.options, &expected) &&
        p.usable_start == expected.usable_start && p.usable_end == expected.usable_end &&
        p.esp_start == expected.esp_start && p.root_start == expected.root_start &&
        p.root_end == expected.root_end && p.home_end == expected.home_end;
}

static const char *validate_layout(layout_t p, const uint8_t *out, size_t capacity) {
    if (!install_layout_valid(p)) return "inconsistent GPT layout";
    size_t bytes = 3 * p.sector + 2 * TABLE_SIZE;
    if (!out || capacity < bytes) return "insufficient GPT buffer";
    return NULL;
}

static const char *encode(layout_t p, uint8_t *out, uint8_t ids[4][16]) {
    size_t bytes = 3 * p.sector + 2 * TABLE_SIZE;
    for (unsigned i = 0; i < (p.home_end ? 4u : 3u); i++) {
        /* UUIDv4, with the first three fields in EFI byte order. */
        ids[i][7] = (ids[i][7] & 0x0f) | 0x40;
        ids[i][8] = (ids[i][8] & 0x3f) | 0x80;
        for (unsigned j = 0; j < i; j++)
            if (!memcmp(ids[i], ids[j], 16)) return "duplicate GPT GUIDs";
    }

    memset(out, 0, bytes);
    if (p.options.bios) bios_mbr(out, p);
    uint8_t *mbr = out + 446;
    mbr[2] = 2; /* CHS 0/0/2 */
    mbr[4] = 0xee;
    memset(mbr + 5, 0xff, 3);
    le32(mbr + 8, 1);
    le32(mbr + 12, p.total - 1 > UINT32_MAX ? UINT32_MAX : (uint32_t)(p.total - 1));
    out[510] = 0x55;
    out[511] = 0xaa;

    static const uint8_t esp[16] = {0x28,0x73,0x2a,0xc1,0x1f,0xf8,0xd2,0x11,
                                    0xba,0x4b,0x00,0xa0,0xc9,0x3e,0xc9,0x3b};
    static const uint8_t linux_fs[16] = {0xaf,0x3d,0xc6,0x0f,0x83,0x84,0x72,0x47,
                                         0x8e,0x79,0x3d,0x69,0xd8,0x47,0x7d,0xe4};
    uint8_t *table = out + 2 * p.sector;
    entry(table, esp, ids[1], p.esp_start, p.root_start, "SzpontESP");
    entry(table + ENTRY_SIZE, linux_fs, ids[2], p.root_start, p.root_end, "SzpontRoot");
    if (p.home_end) entry(table + 2 * ENTRY_SIZE, linux_fs, ids[3], p.root_end, p.home_end, "SzpontHome");
    memcpy(table + TABLE_SIZE, table, TABLE_SIZE);
    uint32_t crc = crc32(table, TABLE_SIZE);
    header(out + p.sector, &p, ids[0], crc, 0);
    header(out + bytes - p.sector, &p, ids[0], crc, 1);
    return NULL;
}

const char *install_gpt(layout_t p, uint8_t *out, size_t capacity, int (*entropy)(void *, size_t)) {
    const char *error = validate_layout(p, out, capacity);
    if (error) return error;
    uint8_t ids[4][16];
    if (!entropy || entropy(ids, p.home_end ? sizeof(ids) : 48)) return "cannot obtain randomness for GPT GUIDs";
    return encode(p, out, ids);
}

const char *install_gpt_validate(layout_t p, const uint8_t *data, size_t capacity) {
    const char *error = validate_layout(p, data, capacity);
    if (error) return error;
    /* Only the GUIDs vary. Rebuild both copies, including CRCs and padding. */
    uint8_t ids[4][16], expected[INSTALL_GPT_MAX];
    memcpy(ids[0], data + p.sector + 56, 16);
    memcpy(ids[1], data + 2 * p.sector + 16, 16);
    memcpy(ids[2], data + 2 * p.sector + ENTRY_SIZE + 16, 16);
    if (p.home_end) memcpy(ids[3], data + 2 * p.sector + 2 * ENTRY_SIZE + 16, 16);
    /* Older UEFI installations have an all-zero bootstrap. Reconstruct
     * either variant exactly, even when probing before the ESP is read. */
    if (p.sector == 512 && data[0]) p.options.bios = true;
    error = encode(p, expected, ids);
    if (error) return error;
    return memcmp(data, expected, 3 * p.sector + 2 * TABLE_SIZE) ? "invalid GPT metadata" : NULL;
}
