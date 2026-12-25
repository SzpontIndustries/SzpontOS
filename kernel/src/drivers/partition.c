/* Partition discovery. All LBAs below are in logical disk sectors. */
#include <drivers/block.h>
#include <kernel/kprint.h>
#include <kernel/string.h>
#include <mm/heap.h>
#include <uapi/linux/szpont_block.h>

/* On-disk little-endian layouts on x86_64. Only the fixed part of a GPT
 * entry is needed, but its full advertised stride participates in the CRC. */
typedef struct __attribute__((packed)) {
    uint8_t boot, chs_start[3], type, chs_end[3];
    uint32_t first, count;
} mbr_entry_t;

typedef struct __attribute__((packed)) {
    uint8_t signature[8];
    uint32_t revision, size, crc, reserved;
    uint64_t self, alternate, first, last;
    uint8_t guid[16];
    uint64_t entries;
    uint32_t count, stride, entries_crc;
} gpt_header_t;

typedef struct __attribute__((packed)) {
    uint8_t type[16], guid[16];
    uint64_t first, last, attributes;
} gpt_entry_t;

_Static_assert(sizeof(mbr_entry_t) == 16 && sizeof(gpt_header_t) == 92, "partition table layout");

/* Bound allocations and CRC work on a corrupt or unsupported disk. */
#define GPT_TABLE_LIMIT (1024 * 1024)
static const uint8_t null_guid[16];

typedef struct {
    partition_status_t status;
    uint64_t data_begin, data_end;
    block_device_t *parts;
    size_t count, capacity;
    bool reserved; /* Installer holds the physical I/O slot for the whole scan. */
    const struct szpont_blk_reinstall *reinstall;
    int error;
} partition_result_t;

static void partition_result_init(partition_result_t *result, block_device_t *parts, size_t capacity) {
    *result = (partition_result_t){
        .status = PARTITION_INCOMPLETE, .parts = parts, .capacity = parts ? capacity : 0
    };
}

static void partition_result_reset(partition_result_t *result, const block_device_t *disk) {
    result->status = PARTITION_INCOMPLETE;
    result->count = 0;
    result->error = 0;
    if (result->capacity) memset(result->parts, 0, result->capacity * sizeof(*result->parts));
    /* Detect the installer's first backup write even on non-GPT disks.
     * MBR partitions may legitimately extend into these default margins. */
    uint64_t entries = DIV_ROUND_UP(16384, disk->sector_size);
    result->data_begin = 2 + entries;
    result->data_end = disk->sector_count > entries + 1 ? disk->sector_count - entries - 1 : 0;
}

static uint32_t crc32(const uint8_t *data, size_t len) {
    uint32_t crc = UINT32_MAX;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320U : 0);
    }
    return ~crc;
}

static void format_guid(char *out, const uint8_t *g) {
    /* EFI GUIDs store the first three fields in little-endian order. */
    ksnprintf(out, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
              g[3], g[2], g[1], g[0], g[5], g[4], g[7], g[6], g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
}

const char *partition_status_name(partition_status_t status) {
    switch (status) {
    case PARTITION_INCOMPLETE: return "incomplete";
    case PARTITION_UNRECOGNIZED: return "unrecognized";
    case PARTITION_MBR: return "mbr";
    case PARTITION_GPT: return "gpt";
    case PARTITION_GPT_DEGRADED: return "gpt-degraded";
    case PARTITION_REJECTED: return "rejected";
    case PARTITION_IO_ERROR: return "io-error";
    case PARTITION_STALE: return "stale";
    }
    return "unknown";
}

typedef enum { GPT_OK, GPT_INVALID, GPT_IO, GPT_RESOURCE, GPT_NOMEM } gpt_result_t;

static int scan_read(const partition_result_t *result, block_device_t *disk, uint64_t lba,
                     uint32_t count, void *buf) {
    return result->reserved ? block_read_locked(disk, lba, count, buf) : block_read(disk, lba, count, buf);
}

static gpt_result_t read_gpt(block_device_t *disk, uint8_t *sector, bool backup,
                             gpt_header_t *header, uint8_t **out, const partition_result_t *result) {
    uint64_t end = disk->sector_count - 1;
    if (end < 5) return GPT_INVALID;
    if (scan_read(result, disk, backup ? end : 1, 1, sector)) return GPT_IO;
    gpt_header_t *h = (gpt_header_t *)sector;
    if (memcmp(h->signature, "EFI PART", 8) || h->revision != 0x10000 || h->reserved ||
        h->size < sizeof(*h) || h->size > disk->sector_size || h->self != (backup ? end : 1) ||
        h->alternate != (backup ? 1 : end) || !memcmp(h->guid, null_guid, 16)) return GPT_INVALID;
    uint32_t expected = h->crc;
    h->crc = 0;
    if (crc32(sector, h->size) != expected || !h->count || h->stride < 128 || (h->stride & (h->stride - 1)))
        return GPT_INVALID;

    uint64_t bytes = (uint64_t)h->count * h->stride;
    if (bytes > GPT_TABLE_LIMIT) return GPT_RESOURCE;
    uint64_t blocks = DIV_ROUND_UP(bytes, disk->sector_size);
    /* Reserve room for both copies even if only one survives. */
    if (h->first < 2 + blocks || h->first > h->last || h->last >= end || end - h->last <= blocks)
        return GPT_INVALID;
    if (backup) {
        if (h->entries <= h->last || h->entries > end - blocks) return GPT_INVALID;
    } else if (h->entries < 2 || h->entries > h->first - blocks) {
        return GPT_INVALID;
    }
    uint8_t *table = kmalloc(blocks * disk->sector_size);
    if (!table) return GPT_NOMEM;
    int rc = scan_read(result, disk, h->entries, blocks, table);
    if (rc || crc32(table, bytes) != h->entries_crc) {
        kfree(table);
        return rc ? GPT_IO : GPT_INVALID;
    }
    *header = *h;
    *out = table;
    return GPT_OK;
}

/* Validate every range before publishing any device, preserving holes in
 * partition numbering. The caller owns the staged devices until registration. */
static block_device_t *add_partition(block_device_t *disk, partition_result_t *result,
                                     uint32_t number, uint64_t first, uint64_t last) {
    if (result->count >= result->capacity) {
        result->status = PARTITION_INCOMPLETE;
        return NULL;
    }
    if (!first || first > last || last >= disk->sector_count) goto invalid;
    for (size_t i = 0; i < result->count; ++i) {
        const block_device_t *other = &result->parts[i];
        if (first < other->start_lba + other->sector_count && other->start_lba <= last) goto invalid;
    }
    block_device_t *part = &result->parts[result->count++];
    part->parent = disk;
    part->partition = number;
    part->start_lba = first;
    part->sector_count = last - first + 1;
    return part;
invalid:
    result->status = PARTITION_REJECTED;
    return NULL;
}

static bool name_partition(block_device_t *part) {
    block_device_t *disk = part->parent;
    char suffix[12];
    char tail = disk->name[strlen(disk->name) - 1];
    ksnprintf(suffix, sizeof(suffix), "%s%u", tail >= '0' && tail <= '9' ? "p" : "", part->partition);
    if (strlen(disk->name) + strlen(suffix) >= sizeof(part->name)) return false;
    ksnprintf(part->name, sizeof(part->name), "%s%s", disk->name, suffix);
    return true;
}

static void scan_gpt(block_device_t *disk, uint8_t *sector, partition_result_t *result) {
    gpt_header_t a, b;
    uint8_t *primary = NULL, *backup = NULL;
    gpt_result_t p = read_gpt(disk, sector, false, &a, &primary, result);
    gpt_result_t q = read_gpt(disk, sector, true, &b, &backup, result);
    result->status = PARTITION_REJECTED;
    /* Only proven corruption allows fallback to a single copy. */
    if (p == GPT_IO || q == GPT_IO) {
        result->status = PARTITION_IO_ERROR;
        goto out;
    }
    if (p == GPT_RESOURCE || q == GPT_RESOURCE || p == GPT_NOMEM || q == GPT_NOMEM) {
        result->error = p == GPT_NOMEM || q == GPT_NOMEM ? -12 : -28;
        result->status = PARTITION_INCOMPLETE;
        goto out;
    }
    if (result->reserved && (!primary || !backup)) goto out;
    if (!primary && !backup) goto out;
    if (primary && backup && (a.first != b.first || a.last != b.last || memcmp(a.guid, b.guid, 16) ||
                              a.count != b.count || a.stride != b.stride || a.entries_crc != b.entries_crc ||
                              memcmp(primary, backup, a.count * a.stride))) goto out;
    if (!primary) klog_warn("GPT: %s using backup table", disk->name);
    if (!backup) klog_warn("GPT: %s invalid backup table", disk->name);
    const gpt_header_t *h = primary ? &a : &b;
    if (result->reinstall) {
        const struct szpont_blk_reinstall *pin = result->reinstall;
        if (!primary || !backup || a.size != sizeof(a) || b.size != sizeof(b) ||
            a.count != 128 || a.stride != 128 || a.entries != 2 || b.entries != a.last + 1 ||
            a.first != 2 + 16384 / disk->sector_size || a.last + 2 + 16384 / disk->sector_size != disk->sector_count ||
            memcmp(a.guid, pin->disk_guid, 16) || a.entries_crc != pin->entries_crc) goto out;
    }
    /* The usable range excludes both arrays, including relocated or larger
     * arrays and the reserved space for a damaged copy. */
    result->data_begin = h->first;
    result->data_end = h->last + 1;
    const uint8_t *table = primary ? primary : backup;
    for (uint32_t i = 0; i < h->count; ++i) {
        const gpt_entry_t *entry = (const gpt_entry_t *)(table + i * h->stride);
        if (!memcmp(entry->type, null_guid, 16)) continue;
        if (result->reinstall) {
            /* Root and home share a type GUID. Require the exact role label
             * as well as order, so a swapped pair cannot authorize a format. */
            static const uint16_t labels[3][36] = {u"SzpontESP", u"SzpontRoot", u"SzpontHome"};
            if (i >= 3 || entry->attributes || !memcmp(entry->guid, h->guid, 16) ||
                memcmp(entry + 1, labels[i], sizeof(labels[i]))) goto out;
        }
        if (!memcmp(entry->guid, null_guid, 16) || entry->first < h->first || entry->last > h->last) goto out;
        block_device_t *part = add_partition(disk, result, i + 1, entry->first, entry->last);
        if (!part) goto out;
        format_guid(part->partuuid, entry->guid);
        memcpy(part->gpt_type, entry->type, sizeof(part->gpt_type));
        part->read_only = (entry->attributes & (1ULL << 60)) != 0;
    }
    result->status = primary && backup ? PARTITION_GPT : PARTITION_GPT_DEGRADED;
out:
    kfree(primary);
    kfree(backup);
}

static void scan_table(block_device_t *disk, uint8_t *sector, partition_result_t *result) {
    result->status = PARTITION_REJECTED;
    const mbr_entry_t *entries = (const mbr_entry_t *)(sector + 446);
    if (result->reserved) {
        /* Require a full protective MBR, never a hybrid or a partial write. */
        if (entries[0].boot || entries[0].type != 0xee || entries[0].first != 1 ||
            entries[0].count != MIN(disk->sector_count - 1, UINT32_MAX)) return;
        for (unsigned i = 1; i < 4; ++i)
            if (entries[i].type || entries[i].first || entries[i].count || entries[i].boot) return;
        scan_gpt(disk, sector, result);
        return;
    }
    for (unsigned i = 0; i < 4; ++i) {
        if (entries[i].type == 0xee) {
            /* Never expose a protective or hybrid MBR as writable partitions. */
            if (entries[i].first == 1 && entries[i].count) scan_gpt(disk, sector, result);
            return;
        }
    }
    uint32_t signature;
    memcpy(&signature, sector + 440, sizeof(signature));
    for (unsigned i = 0; i < 4; ++i) {
        const mbr_entry_t *entry = &entries[i];
        if (!entry->type) continue;
        if ((entry->boot && entry->boot != 0x80) || !entry->count) return;
        uint64_t last = (uint64_t)entry->first + entry->count - 1;
        block_device_t *part = add_partition(disk, result, i + 1, entry->first, last);
        if (!part) return;
        /* Include extended containers in overlap checks, but do not mount them. */
        result->data_begin = MIN(result->data_begin, part->start_lba);
        result->data_end = MAX(result->data_end, last + 1);
        if (entry->type == 0x05 || entry->type == 0x0f || entry->type == 0x85) part->partition = 0;
        if (signature) ksnprintf(part->partuuid, sizeof(part->partuuid), "%08x-%02x", signature, i + 1);
    }
    result->status = PARTITION_MBR;
}

static bool scan_disk(block_device_t *disk, uint8_t *sector, partition_result_t *result) {
    partition_result_reset(result, disk);
    if (!sector || !result->parts) return false;
    if (scan_read(result, disk, 0, 1, sector)) {
        result->status = PARTITION_IO_ERROR;
        klog_warn("BlockDev: cannot read sector 0 of %s", disk->name);
        return false;
    }
    if (sector[510] != 0x55 || sector[511] != 0xaa) {
        result->status = PARTITION_UNRECOGNIZED;
        return false;
    }
    scan_table(disk, sector, result);
    if (result->status == PARTITION_MBR || result->status == PARTITION_GPT || result->status == PARTITION_GPT_DEGRADED)
        return true;
    klog_warn("BlockDev: %s partition table on %s", partition_status_name(result->status), disk->name);
    return false;
}

static int select_partitions(block_device_t *disk, partition_result_t *result) {
    size_t count = 0;
    for (size_t i = 0; i < result->count; ++i) {
        block_device_t *staged = &result->parts[i];
        if (staged->parent != disk) return -22;
        /* Compact out extended containers after overlap validation. EBRs
         * are not scanned, so the published MBR remains incomplete. */
        if (!staged->partition && result->status == PARTITION_MBR) {
            continue;
        }
        if (!name_partition(staged)) return -36; /* ENAMETOOLONG */
        if (count != i) result->parts[count] = *staged;
        ++count;
    }
    if (count != result->count) result->status = PARTITION_INCOMPLETE;
    result->count = count;
    return 0;
}

/* Reread both copies under the same hardware slot as admission. Enforce the
 * installer's role order independently of supplied extents and live aliases. */
int partition_check_install_locked(block_device_t *disk, const struct szpont_blk_reinstall *pin,
                                   const struct szpont_blk_fresh *fresh) {
    static const uint8_t esp[16] = {0x28,0x73,0x2a,0xc1,0x1f,0xf8,0xd2,0x11,
                                    0xba,0x4b,0x00,0xa0,0xc9,0x3e,0xc9,0x3b};
    static const uint8_t linux_fs[16] = {0xaf,0x3d,0xc6,0x0f,0x83,0x84,0x72,0x47,
                                         0x8e,0x79,0x3d,0x69,0xd8,0x47,0x7d,0xe4};
    if ((disk->sector_size != 512 && disk->sector_size != 4096) ||
        disk->sector_size != pin->sector_size || disk->sector_count != pin->sector_count) return -22;
    uint64_t mib = 1048576 / disk->sector_size;
    uint64_t journal = SZPONT_REINSTALL_JOURNAL_BYTES / disk->sector_size;
    block_device_t parts[3];
    partition_result_t result;
    partition_result_init(&result, parts, 3);
    result.reserved = true;
    result.reinstall = pin;
    uint8_t *buf = kmalloc(SZPONT_REINSTALL_JOURNAL_BYTES);
    if (!buf) return -12;
    int rc = -22;
    if (!scan_disk(disk, buf, &result)) {
        if (result.status == PARTITION_IO_ERROR) rc = -5;
        else if (result.error) rc = result.error;
        goto out;
    }
    unsigned count = fresh && !pin->home.end_lba ? 2 : 3;
    if (result.status != PARTITION_GPT || result.count != count || result.data_begin != disk->data_begin ||
        result.data_end != disk->data_end || parts[0].start_lba != mib || mib - journal < result.data_begin ||
        parts[0].sector_count != 512 * mib || parts[1].sector_count < 512 * mib ||
        (count == 3 && (parts[2].sector_count < 128 * mib ||
                        result.data_end - parts[2].start_lba - parts[2].sector_count >= mib)))
        goto out;
    const struct szpont_blk_extent *roles[] = {&pin->esp, &pin->root, &pin->home};
    uint64_t next = mib;
    for (unsigned i = 0; i < count; ++i) {
        const block_device_t *part = &parts[i];
        if (part->partition != i + 1 || part->start_lba != next || part->sector_count % mib ||
            memcmp(part->gpt_type, i ? linux_fs : esp, 16) || roles[i]->start_lba != next ||
            memcmp(part->partuuid, roles[i]->partuuid, 37)) goto out;
        next += part->sector_count;
        if (roles[i]->end_lba != next) goto out;
        for (unsigned j = 0; j < i; ++j)
            if (!memcmp(part->partuuid, parts[j].partuuid, 37)) goto out;
    }
    if (fresh) {
        if (count == 2 && (pin->home.start_lba || memcmp(pin->home.partuuid, (char[37]){0}, 37) ||
                           memcmp(fresh->home_uuid, null_guid, 16))) goto out;
        if (!memcmp(fresh->root_uuid, fresh->home_uuid, 16)) goto out;
        for (unsigned i = 1; i < count; ++i) {
            const uint8_t *uuid = i == 1 ? fresh->root_uuid : fresh->home_uuid;
            if (block_read_locked(disk, parts[i].start_lba, 4096 / disk->sector_size, buf)) {
                rc = -5;
                goto out;
            }
            const uint8_t *sb = buf + 1024;
            if (sb[56] != 0x53 || sb[57] != 0xef || !memcmp(uuid, null_guid, 16) ||
                memcmp(sb + 104, uuid, 16)) goto out;
        }
        rc = 0;
        goto out;
    }
    if (block_read_locked(disk, mib - journal, journal, buf)) { rc = -5; goto out; }
    /* During ordered erasure only the first sector is guaranteed to remain.
     * Userland authenticates the complete payload before leaving inspection. */
    for (size_t i = 0; i < SZPONT_REINSTALL_JOURNAL_BYTES; ++i) {
        if (!buf[i]) continue;
        bool clearing = !memcmp(buf + 32, "SZDONE02", 8);
        if (!clearing && memcmp(buf + 32, "SZKEEP02", 8)) goto out;
        for (unsigned j = 0; j < 3; ++j) {
            size_t off = SZPONT_REINSTALL_IDS_OFFSET + j * 37;
            if (clearing && off + 37 > disk->sector_size) break;
            if (memcmp(buf + off, parts[j].partuuid, 37)) goto out;
        }
        break;
    }
    rc = 0;
out:
    memset(buf, 0, SZPONT_REINSTALL_JOURNAL_BYTES);
    kfree(buf);
    return rc;
}

int partition_scan_reserved_locked(struct file_descriptor *owner, block_device_t *disk) {
    uint8_t *sector = kmalloc(disk->sector_size);
    if (!sector) return -12;
    block_device_t *parts = kmalloc(BLOCK_MAX_DEVICES * sizeof(*parts));
    if (!parts) {
        kfree(sector);
        return -12;
    }
    partition_result_t result;
    partition_result_init(&result, parts, BLOCK_MAX_DEVICES);
    result.reserved = true;
    scan_disk(disk, sector, &result);
    kfree(sector);

    int rc = -22;
    if (result.status == PARTITION_IO_ERROR) rc = -5;
    else if (result.status == PARTITION_INCOMPLETE) rc = result.error ? result.error : -28;
    else if (result.status == PARTITION_GPT && result.count) {
        rc = select_partitions(disk, &result);
        if (!rc) rc = block_publish_reserved_partitions_locked(owner, disk, parts, result.count,
                                                               result.data_begin, result.data_end);
    }
    kfree(parts);
    return rc;
}

static void register_partitions(block_device_t *disk, partition_result_t *result) {
    int rc = select_partitions(disk, result);
    if (!rc) rc = block_register_partitions(disk, result->parts, result->count);
    if (rc) {
        result->status = PARTITION_INCOMPLETE;
        const char *reason = rc == -36 ? "partition name too long" :
                             rc == -12 ? "out of memory for partitions or DevFS nodes" :
                             rc == -28 ? "insufficient registry slots or DevFS space" :
                             rc == -17 ? "duplicate device name or partition number" :
                             rc == -19 ? "unregistered disk" : "invalid partition candidate";
        klog_error("BlockDev: cannot publish partitions on %s: %s (%d)", disk->name, reason, rc);
    }
}

void block_scan_partitions(void) {
    size_t disks = block_device_get_count();
    uint8_t *sector = kmalloc(PAGE_SIZE);
    block_device_t *parts = kcalloc(BLOCK_MAX_DEVICES, sizeof(*parts));
    partition_result_t result;
    partition_result_init(&result, parts, BLOCK_MAX_DEVICES);
    if (!sector || !parts) {
        klog_error("BlockDev: no memory for partition scan");
    }
    for (size_t i = 0; i < disks; ++i) {
        block_device_t *disk = block_device_get_by_index(i);
        /* Published children live until reboot; never revalidate old aliases
         * by scanning over an existing registry. */
        if (disk->parent || disk->partition_table == PARTITION_STALE) continue;
        disk->partition_table = PARTITION_INCOMPLETE;
        bool valid = scan_disk(disk, sector, &result);
        disk->data_begin = result.data_begin;
        disk->data_end = result.data_end;
        if (valid) register_partitions(disk, &result);
        disk->partition_table = result.status;
    }
    kfree(parts);
    kfree(sector);
}
