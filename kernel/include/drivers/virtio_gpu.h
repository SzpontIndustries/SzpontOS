/*
 * SzpontOS - VirtIO GPU Driver Header (<drivers/virtio_gpu.h>)
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#ifndef SZPONTOS_DRIVERS_VIRTIO_GPU_H
#define SZPONTOS_DRIVERS_VIRTIO_GPU_H

#include <kernel/types.h>
#include <drivers/pci.h>
#include <drivers/virtqueue.h>
#include <drivers/virtio_pci.h>

#define VIRTIO_GPU_VENDOR_ID         0x1AF4
#define VIRTIO_GPU_DEVICE_ID_MODERN  0x1050
#define VIRTIO_GPU_DEVICE_ID_LEGACY  0x1010

#define VIRTIO_GPU_F_VIRGL           (1 << 0)
#define VIRTIO_GPU_F_CONTEXT_INIT    (1 << 4)
#define VIRTIO_GPU_F_EDID            (1 << 1)

/* VirtIO GPU Control Types */
enum virtio_gpu_ctrl_type {
    VIRTIO_GPU_UNDEFINED = 0,

    /* 2D Commands */
    VIRTIO_GPU_CMD_GET_DISPLAY_INFO = 0x0100,
    VIRTIO_GPU_CMD_RESOURCE_CREATE_2D,
    VIRTIO_GPU_CMD_RESOURCE_UNREF,
    VIRTIO_GPU_CMD_SET_SCANOUT,
    VIRTIO_GPU_CMD_RESOURCE_FLUSH,
    VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D,
    VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING,
    VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING,
    VIRTIO_GPU_CMD_GET_CAPSET_INFO,
    VIRTIO_GPU_CMD_GET_CAPSET,
    VIRTIO_GPU_CMD_GET_EDID,

    /* 3D Commands */
    VIRTIO_GPU_CMD_CTX_CREATE = 0x0200,
    VIRTIO_GPU_CMD_CTX_DESTROY,
    VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE,
    VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE,
    VIRTIO_GPU_CMD_RESOURCE_CREATE_3D,
    VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D,
    VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D,
    VIRTIO_GPU_CMD_SUBMIT_3D,
    VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB,
    VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB,

    VIRTIO_GPU_CMD_UPDATE_CURSOR = 0x0300,
    VIRTIO_GPU_CMD_MOVE_CURSOR,

    /* Success Responses */
    VIRTIO_GPU_RESP_OK_NODATA = 0x1100,
    VIRTIO_GPU_RESP_OK_DISPLAY_INFO,
    VIRTIO_GPU_RESP_OK_CAPSET_INFO,
    VIRTIO_GPU_RESP_OK_CAPSET,
    VIRTIO_GPU_RESP_OK_EDID,

    /* Error Responses */
    VIRTIO_GPU_RESP_ERR_UNSPEC = 0x1200,
    VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY,
    VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID,
    VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID,
    VIRTIO_GPU_RESP_ERR_INVALID_CONTEXT_ID,
    VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER,
};

/* Pixel Formats */
enum virtio_gpu_formats {
    VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM = 1,
    VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM = 2,
    VIRTIO_GPU_FORMAT_A8R8G8B8_UNORM = 3,
    VIRTIO_GPU_FORMAT_X8R8G8B8_UNORM = 4,
    VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM = 67,
    VIRTIO_GPU_FORMAT_X8B8G8R8_UNORM = 68,
};

#define VIRTIO_GPU_FLAG_FENCE (1 << 0)

/* VirtIO GPU Command Header */
typedef struct __attribute__((packed)) {
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint8_t  ring_idx;
    uint8_t  padding[3];
} virtio_gpu_ctrl_hdr_t;

#define VIRTIO_GPU_CURSOR_SIZE 64U
typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t scanout_id, x, y, padding;
    uint32_t resource_id, hot_x, hot_y, padding2;
} virtio_gpu_update_cursor_t;

typedef struct __attribute__((packed)) {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
} virtio_gpu_rect_t;

/* VIRTIO_GPU_CMD_RESOURCE_CREATE_2D */
typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t resource_id;
    uint32_t format;
    uint32_t width;
    uint32_t height;
} virtio_gpu_resource_create_2d_t;

/* VIRTIO_GPU_CMD_SET_SCANOUT */
typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    virtio_gpu_rect_t r;
    uint32_t scanout_id;
    uint32_t resource_id;
} virtio_gpu_set_scanout_t;

/* VIRTIO_GPU_CMD_RESOURCE_FLUSH */
typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    virtio_gpu_rect_t r;
    uint32_t resource_id;
    uint32_t padding;
} virtio_gpu_resource_flush_t;

/* VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D */
typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    virtio_gpu_rect_t r;
    uint64_t offset;
    uint32_t resource_id;
    uint32_t padding;
} virtio_gpu_transfer_to_host_2d_t;

/* Memory entry for attach backing */
typedef struct __attribute__((packed)) {
    uint64_t addr;
    uint32_t length;
    uint32_t padding;
} virtio_gpu_mem_entry_t;

/* VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING */
typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t resource_id;
    uint32_t nr_entries;
} virtio_gpu_resource_attach_backing_t;

/* VIRTIO_GPU_RESP_OK_DISPLAY_INFO */
#define VIRTIO_GPU_MAX_SCANOUTS 16
typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    struct {
        virtio_gpu_rect_t r;
        uint32_t enabled;
        uint32_t flags;
    } pmodes[VIRTIO_GPU_MAX_SCANOUTS];
} virtio_gpu_resp_display_info_t;

#define VIRTIO_GPU_EDID_MAX 1024
typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t scanout_id, padding;
} virtio_gpu_get_edid_t;

typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t size, padding;
    uint8_t edid[VIRTIO_GPU_EDID_MAX];
} virtio_gpu_resp_edid_t;

/* 3D Box definition */
typedef struct __attribute__((packed)) {
    uint32_t x;
    uint32_t y;
    uint32_t z;
    uint32_t w;
    uint32_t h;
    uint32_t d;
} virtio_gpu_box_t;

/* VIRTIO_GPU_CMD_RESOURCE_CREATE_3D */
typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t resource_id;
    uint32_t target;
    uint32_t format;
    uint32_t bind;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t array_size;
    uint32_t last_level;
    uint32_t nr_samples;
    uint32_t flags;
    uint32_t padding;
} virtio_gpu_resource_create_3d_t;

/* VIRTIO_GPU_CMD_CTX_CREATE */
typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t nlen;
    uint32_t context_init;
    char debug_name[64];
} virtio_gpu_ctx_create_t;

/* VIRTIO_GPU_CMD_CTX_DESTROY */
typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
} virtio_gpu_ctx_destroy_t;

/* VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE, VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE */
typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t resource_id;
    uint32_t padding;
} virtio_gpu_ctx_resource_t;

/* VIRTIO_GPU_CMD_SUBMIT_3D */
typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t size;
    uint32_t padding;
} virtio_gpu_cmd_submit_t;

/* VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D, VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D */
typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    virtio_gpu_box_t box;
    uint64_t offset;
    uint32_t resource_id;
    uint32_t level;
    uint32_t stride;
    uint32_t layer_stride;
} virtio_gpu_transfer_host_3d_t;

/* Virgl Capability Sets */
#define VIRTIO_GPU_CAPSET_VIRGL  1
#define VIRTIO_GPU_CAPSET_VIRGL2 2

/* VIRTIO_GPU_CMD_GET_CAPSET_INFO */
typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t capset_index;
    uint32_t padding;
} virtio_gpu_get_capset_info_t;

/* VIRTIO_GPU_RESP_OK_CAPSET_INFO */
typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t capset_id;
    uint32_t capset_max_version;
    uint32_t capset_max_size;
    uint32_t padding;
} virtio_gpu_resp_capset_info_t;

/* VIRTIO_GPU_CMD_GET_CAPSET */
typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t capset_id;
    uint32_t capset_version;
} virtio_gpu_get_capset_t;

/* Public API */
typedef struct {
    uint64_t version, epoch; /* epoch changes only on routing changes or reset */
    uint32_t scanout_id, width, height; /* zero dimensions: no usable preference */
    uint32_t edid_len; /* validated bytes belonging to this version, or zero */
    uint8_t edid[VIRTIO_GPU_EDID_MAX];
    bool connected;
} virtio_gpu_output_t;

bool virtio_gpu_get_output(virtio_gpu_output_t *out);
void virtio_gpu_probe_output(void); /* sleepable */
bool virtio_gpu_init(pci_device_t *pci_dev);
bool virtio_gpu_is_active(void);
bool virtio_gpu_has_cursor(void);
int virtio_gpu_cursor(bool update, const uint32_t *pixels, uint32_t hot_x, uint32_t hot_y,
                      bool move, int32_t x, int32_t y);
void virtio_gpu_cursor_release(void);
bool virtio_gpu_has_virgl(void);
int virtio_gpu_present(const uint32_t *src, size_t pitch, size_t bo_bytes, virtio_gpu_rect_t view,
                       uint32_t ctx_id, uint32_t host_resource, const virtio_gpu_output_t *output,
                       uint64_t expected_generation, uint64_t *generation);
/* Pitch in pixels; damage is relative to the active viewport. */
int virtio_gpu_present_damage(const uint32_t *src, size_t pitch, size_t bo_bytes,
                              virtio_gpu_rect_t view, virtio_gpu_rect_t damage,
                              uint32_t ctx_id, uint32_t host_resource, uint64_t generation);
bool virtio_gpu_unref_resource(uint32_t id);
int virtio_gpu_disable(uint64_t preserve_generation);
void virtio_gpu_resume_console(void);
pci_device_t *virtio_gpu_get_pci_dev(void);
void virtio_gpu_get_resolution(uint32_t *w, uint32_t *h);
uint32_t virtio_gpu_get_pitch(void);
int virtio_gpu_get_irq_vector(void);
uint64_t virtio_gpu_get_irq_count(void);
uint64_t virtio_gpu_get_wait_sleeps(void);
uint64_t virtio_gpu_get_present_count(void);
/* Boot-only, after PID 1 and sched_init, before sched_start. */
bool virtio_gpu_start_worker(void);
void virtio_gpu_flush(uint32_t x, uint32_t y, uint32_t w, uint32_t h);
bool virtio_gpu_blit(const uint32_t *src, size_t pitch_pixels, size_t dst_x, size_t dst_y, size_t w, size_t h);
bool virtio_gpu_blit_generation(const uint32_t *src, size_t pitch_pixels, size_t dst_x, size_t dst_y,
                                size_t w, size_t h, uint64_t generation);

/* 3D / Virgl API */
bool virtio_gpu_has_context_init(void);
int virtio_gpu_create_context(uint32_t ctx_id, uint32_t capset);
int virtio_gpu_destroy_context(uint32_t ctx_id);
int virtio_gpu_create_3d_resource(uint32_t ctx_id, uint32_t res_id, uint32_t target, uint32_t format,
                                  uint32_t bind, uint32_t width, uint32_t height,
                                  uint32_t depth, uint32_t array_size, uint32_t last_level,
                                  uint32_t nr_samples, uint32_t flags, uintptr_t phys_addr, size_t size);
int virtio_gpu_context_resource(uint32_t ctx_id, uint32_t res_id, bool attach);
int virtio_gpu_submit_3d(uint32_t ctx_id, const void *cmd_buf, size_t size, uint64_t fence_id);
int virtio_gpu_transfer_to_host_3d(uint32_t ctx_id, uint32_t res_id, uint64_t offset,
                                   uint32_t level, uint32_t stride, uint32_t layer_stride,
                                   const virtio_gpu_box_t *box);
int virtio_gpu_transfer_from_host_3d(uint32_t ctx_id, uint32_t res_id, uint64_t offset,
                                     uint32_t level, uint32_t stride, uint32_t layer_stride,
                                     const virtio_gpu_box_t *box);
int virtio_gpu_get_caps(uint32_t cap_set_id, uint32_t cap_set_ver, void *out_caps, size_t max_size);
uint32_t virtio_gpu_get_supported_capsets(void);
uint32_t virtio_gpu_alloc_resource_id(void);
uint64_t virtio_gpu_alloc_fence_id(void);

#endif /* SZPONTOS_DRIVERS_VIRTIO_GPU_H */
