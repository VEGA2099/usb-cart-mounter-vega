/*
 * CartMount shared IPC protocol.
 *
 * Used by:
 *   - cm_usb    (sysmodule, server of "cm:usb")       : owns the USB drive via libusbhsfs
 *   - ams.mitm  (server of "cm:srv", client of cm:usb): virtual game card + NCA decryption
 *   - ncm/loader (clients of "cm:srv")
 *   - cartmount.ovl (Ultrahand overlay, client of both)
 *
 * Plain C so that it can be included from libnx C code and from C++.
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <switch/types.h>

#define CM_PROTOCOL_VERSION      2

#define CM_USB_SERVICE_NAME      "cm:usb"
#define CM_SRV_SERVICE_NAME      "cm:srv"

#define CM_USB_PROGRAM_ID        0x420000000000CA4DULL

#define CM_PATH_MAX              0x300
#define CM_NAME_MAX              0x100

/* Virtual game card handles always have these high bits, so they never collide with real FS handles. */
#define CM_VIRTUAL_HANDLE_MAGIC  0x7C4D0000u
#define CM_VIRTUAL_HANDLE_MASK   0xFFFF0000u
#define CM_IS_VIRTUAL_HANDLE(h)  ((((u32)(h)) & CM_VIRTUAL_HANDLE_MASK) == CM_VIRTUAL_HANDLE_MAGIC)

/* ------------------------------------------------------------------ */
/* cm:usb                                                              */
/* ------------------------------------------------------------------ */
typedef enum {
    CmUsbCmd_GetStatus      = 0,  /* out CmUsbStatus                                       */
    CmUsbCmd_ListDevices    = 1,  /* out buffer CmUsbDevice[], out u32 count               */
    CmUsbCmd_ReadDirectory  = 2,  /* in buffer path, in u32 offset, out buffer CmDirEntry[], out u32 count, out u32 total */
    CmUsbCmd_OpenImage      = 3,  /* in buffer path, out CmUsbImageInfo                    */
    CmUsbCmd_CloseImage     = 4,  /* in u32 generation                                     */
    CmUsbCmd_ReadImage      = 5,  /* in u64 offset, in u32 generation, out buffer data     */
    CmUsbCmd_GetStatusEvent = 6,  /* out copy handle (signalled on USB attach/detach)      */
    CmUsbCmd_SetKeepAwake   = 7,  /* in u32 enabled (reports user activity to idle:sys)    */
    /* Auxiliary file slot (independent of the image): scans, cache unpacking, installs. */
    CmUsbCmd_AuxOpen        = 8,  /* in buffer path, in u32 mode (CmAuxMode), out u64 size */
    CmUsbCmd_AuxRead        = 9,  /* in u64 offset, out buffer data, out u64 read          */
    CmUsbCmd_AuxWrite       = 10, /* in u64 offset, in buffer data                          */
    CmUsbCmd_AuxClose       = 11, /*                                                        */
    CmUsbCmd_Rename         = 12, /* in buffer from, in buffer to (replaces existing)       */
    CmUsbCmd_MakeDirectory  = 13, /* in buffer path (parents created too)                    */
    CmUsbCmd_DeleteFile     = 14, /* in buffer path                                          */
    CmUsbCmd_ClearReadOnly  = 15, /* in buffer path (recursive), out u32 files changed       */
} CmUsbCmd;

typedef enum {
    CmAuxMode_Read  = 0,
    CmAuxMode_Write = 1,          /* create or truncate */
} CmAuxMode;

typedef struct {
    u32 protocol_version;
    u32 device_count;
    u32 image_open;
    u32 image_generation;
    u64 image_size;
    u32 keep_awake;
    u32 last_errno;
    u32 last_result;
    u32 reserved;
    char image_path[CM_PATH_MAX];
} CmUsbStatus;

typedef struct {
    char name[32];          /* e.g. "ums0:" */
    char product[64];
    u64 capacity;
    u8 fs_type;             /* UsbHsFsDeviceFileSystemType */
    u8 write_protect;
    u8 reserved[6];
} CmUsbDevice;

typedef struct {
    char name[CM_NAME_MAX];
    u8 is_dir;
    u8 reserved[7];
    u64 size;
} CmDirEntry;

typedef struct {
    u64 size;
    u32 generation;
    u32 reserved;
} CmUsbImageInfo;

/* ------------------------------------------------------------------ */
/* cm:srv (hosted by ams.mitm)                                         */
/* ------------------------------------------------------------------ */
typedef enum {
    CmSrvCmd_GetStatus              = 0,  /* out CmSrvStatus                                        */
    CmSrvCmd_Mount                  = 1,  /* in buffer path                                          */
    CmSrvCmd_Unmount                = 2,  /*                                                         */
    CmSrvCmd_OpenSecureFileSystem   = 3,  /* out IFileSystem, out u32 handle    (ncm)               */
    CmSrvCmd_OpenCodeFileSystem     = 4,  /* in u64 program_id, out IFileSystem (loader)            */
    CmSrvCmd_IsVirtualProgram       = 5,  /* in u64 program_id, out bool                             */
    CmSrvCmd_GetHandle              = 6,  /* out u32 handle (0 if not mounted)                       */
    CmSrvCmd_ListPrograms           = 7,  /* out buffer CmProgramInfo[], out u32 count                */
    CmSrvCmd_GetNcaInfoByPath       = 8,  /* (ncm/loader internal)                                    */
    CmSrvCmd_ReportClientLog        = 9,  /* (ncm/loader internal)                                    */
} CmSrvCmd;

typedef enum {
    CmState_Empty    = 0,
    CmState_Mounted  = 1,
    CmState_Error    = 2,
    CmState_Busy     = 3,
} CmState;

typedef enum {
    CmImageKind_None = 0,
    CmImageKind_Xci  = 1,
    CmImageKind_Nsp  = 2,
} CmImageKind;

typedef struct {
    u32 protocol_version;
    u32 state;              /* CmState */
    u32 kind;               /* CmImageKind */
    u32 handle;
    u32 last_result;
    u32 program_count;
    u32 nca_count;
    u32 physical_card_present;
    u32 progress_permille;  /* while Busy: 0..1000, or 0xFFFFFFFF if unknown */
    u32 reserved;
    u64 application_id;     /* first application id on the card */
    u64 image_size;
    char path[CM_PATH_MAX];
    char message[CM_NAME_MAX];
} CmSrvStatus;

typedef struct {
    u64 program_id;
    u8 content_type;        /* fssystem::NcaHeader::ContentType */
    u8 key_generation;
    u8 has_rights_id;
    u8 reserved[5];
} CmProgramInfo;

#ifdef __cplusplus
}
#endif
