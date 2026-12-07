/* Fixed-width cm:usb card ABI; usable without libnx inside FS and in host tests. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define USBCART_CARD_PAGE_SIZE 0x200u
#define USBCART_CARD_READ_MAX 0x10000u
#define USBCART_CARD_INFO_ENCRYPTED (1u << 0)

typedef struct {
    uint32_t generation;
    uint32_t inserted;
    uint64_t virtual_size;
    uint64_t secure_area_offset;
    uint8_t card_header[0x200];
    uint8_t card_info[0x70];
    uint32_t flags; /* USBCART_CARD_INFO_*; occupies formerly reserved bytes. */
    uint8_t reserved[0x0c];
    uint8_t card_cert[0x200];
    uint8_t card_id_set[0x10];
} UsbCartCardInfo;

typedef struct {
    uint64_t offset;
    uint32_t generation;
    uint32_t pad;
} UsbCartCardReadRequest;

#if defined(__cplusplus)
static_assert(sizeof(UsbCartCardInfo) == 0x4a8, "card info wire size");
static_assert(sizeof(UsbCartCardReadRequest) == 16, "read request wire size");
#else
_Static_assert(sizeof(UsbCartCardInfo) == 0x4a8, "card info wire size");
_Static_assert(sizeof(UsbCartCardReadRequest) == 16, "read request wire size");
#endif
