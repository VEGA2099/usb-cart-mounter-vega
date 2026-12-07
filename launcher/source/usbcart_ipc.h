/*
 * USB Cart Mounter additions to the "cm:usb" service.
 *
 * The USB Cart Mounter sysmodule is a superset of CartMount v1's cm_usb: same title id (0x420000000000CA4D), same
 * service name, commands 0..15 unchanged (see cartmount_ipc.h, kept identical to v1). So CartMount v1,
 * Virtual Game Card Manager and USB Cart Mounter all share one USB sysmodule.
 *
 * Commands 16+ are USB Cart Mounter's virtual game card:
 *   overlay  -> Insert / Eject / GetCardStatus
 *   FS hook  -> GetCardInfo / ReadCard (raw HIPC from inside FS; keep these layouts fixed)
 */
#pragma once

#include "cartmount_ipc.h"
#include "usbcart_card_wire.h"

#ifdef __cplusplus
extern "C" {
#endif

#define USBCART_PROTOCOL_VERSION 1
#define USBCART_FS_SERVICE_NAME "cm:ucart"

typedef enum {
    UsbCartCmd_GetCardStatus = 16,  /* out buffer UsbCartCardStatus                                       */
    UsbCartCmd_Insert        = 17,  /* in USB or sdmc:/games image path, out buffer UsbCartCardStatus     */
    UsbCartCmd_Eject         = 18,  /*                                                                 */
    UsbCartCmd_GetCardInfo   = 19,  /* out buffer UsbCartCardInfo                         (FS hook)        */
    UsbCartCmd_ReadCard      = 20,  /* in u64 offset, in u32 generation, out buffer   (FS hook)        */
    UsbCartCmd_StartGameScan = 21,  /* in u32 flags: bit 0 SD, bit 1 force; joins an existing scan      */
    UsbCartCmd_GetGameScan   = 22,  /* out UsbCartGameScanStatus; no drive I/O                          */
    UsbCartCmd_QueueInsert   = 23,  /* in image path; insert only after this client session closes     */
} UsbCartCmd;

enum { UsbCartScan_Idle, UsbCartScan_Running, UsbCartScan_Complete, UsbCartScan_Failed };
enum { UsbCartScan_SourceSd = 1u, UsbCartScan_Force = 2u };
typedef struct {
    u32 version;
    u32 state;
    u32 sd_source;
    u32 files;
    u32 result;
} UsbCartGameScanStatus;

typedef struct {
    u32  protocol_version;     /* USBCART_PROTOCOL_VERSION                                */
    u32  inserted;             /* a virtual card is ready                             */
    u32  generation;           /* changes on every insert/eject/drive loss            */
    u32  last_result;
    u64  virtual_size;
    u64  secure_area_offset;
    u64  application_id;
    u64  image_size;
    u32  nca_count;
    u32  ticket_count;
    u32  tickets_imported;
    u32  tickets_failed;
    u32  emummc;               /* booted on emuMMC: USB Cart Mounter refuses to do anything        */
    u32  reserved[3];
    char path[CM_PATH_MAX];
    char message[256];
} UsbCartCardStatus;

#ifdef __cplusplus
}
#endif
