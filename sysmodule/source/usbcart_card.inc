/*
 * USB Cart Mounter: the virtual game card inside cm_usb.
 *
 * Included by main.c (shares its state, lock and logging). One card at a time:
 *   Insert(path)  open the NSP on a supported USB drive (as the "image"), build the card layout, import the
 *                 tickets into es, keep the layout in memory and write a copy to sd:/config/usbcart/card.layout
 *   Eject         drop everything; the generation changes so the FS hook sees the card removed
 *   ReadCard      the FS hook's page reads, answered through the layout (header/HFS0 from memory,
 *                 NCA bytes straight from the drive)
 * Drive removal ejects the card (dropIfLostLocked -> usbcartCardDropLocked).
 */

#define USBCART_AUTOMOUNT_PATH "sdmc:/config/usbcart/automount.txt"

#include "usbcart_records.inc"

static u8           *g_usbcart_layout = NULL;
static size_t        g_usbcart_layout_size = 0;
static u32           g_usbcart_generation = 1;

/* Console keys for presenting title-key NCAs as standard-crypto card content (see usbcart_ncakey.h).
 * Lockpick_RCM's prod.keys, looked up in the SD card root first, then its usual folders. USB Cart Mounter
 * does not insert anything without a valid file: until one is found, every insert looks again
 * (so dropping prod.keys on the SD card works without a reboot). */
static UsbCartKeys g_usbcart_keys;
static bool        g_usbcart_have_keys;
static Result      g_usbcart_keys_rc = 0;          /* why the last search failed */
static const char *g_usbcart_keys_message = "";

static Mutex g_usbcart_keys_lock; /* the IPC and auto-mount threads can both look */

static bool usbcartLoadKeysUnlocked(void);
static bool usbcartLoadKeys(void) {
    mutexLock(&g_usbcart_keys_lock);
    const bool ok = usbcartLoadKeysUnlocked();
    mutexUnlock(&g_usbcart_keys_lock);
    return ok;
}
static bool usbcartLoadKeysUnlocked(void) {
    if (g_usbcart_have_keys) return true;
    static const char *const paths[] = { "sdmc:/prod.keys", "sdmc:/switch/prod.keys", "sdmc:/config/usbcart/prod.keys" };
    static char text[0x10000];
    g_usbcart_keys_rc = CM_RESULT(UsbCartErr_NoKeys);
    g_usbcart_keys_message = "prod.keys not found: put it in the SD card root (dump it with Lockpick_RCM)";
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        FILE *f = fopen(paths[i], "rb");
        if (!f) continue;
        const size_t n = fread(text, 1, sizeof(text), f);
        const bool too_big = n == sizeof(text) && fgetc(f) != EOF;
        fclose(f);
        const int parsed = too_big ? USBCART_KEYS_INCOMPLETE : usbcart_keys_parse(&g_usbcart_keys, text, n);
        memset(text, 0, sizeof(text));
        if (parsed == USBCART_KEYS_OK) {
            g_usbcart_have_keys = true;
            g_usbcart_keys_rc = 0;
            g_usbcart_keys_message = "";
            usbcart_set_nca_fixer(usbcart_nca_fix, &g_usbcart_keys);
            logLine("usbcart: console keys loaded from %s (titlekek %08x / key-area %08x / header %s cross-checked)",
                    paths[i], g_usbcart_keys.verified_titlekek, g_usbcart_keys.verified_kaek,
                    g_usbcart_keys.header_verified ? "key" : "not");
            return true;
        }
        memset(&g_usbcart_keys, 0, sizeof(g_usbcart_keys));
        g_usbcart_keys_rc = CM_RESULT(UsbCartErr_BadKeys);
        g_usbcart_keys_message = parsed == USBCART_KEYS_CORRUPT
            ? "prod.keys is damaged (its keys do not match each other): dump it again with Lockpick_RCM"
            : "prod.keys is incomplete (no header / title / key-area keys): dump it again with Lockpick_RCM";
        logLine("usbcart: %s rejected: %s", paths[i], parsed == USBCART_KEYS_CORRUPT ? "keys inconsistent" : "keys missing");
        return false; /* the first file found is the one used; a bad one is not skipped silently */
    }
    logLine("usbcart: no prod.keys on the SD card; inserting is disabled until one is found");
    return false;
}
static UsbCartCardStatus g_usbcart_status;
static int           g_usbcart_emummc = -1;   /* -1 = not checked yet */
static UsbCartContainer *g_usbcart_container;
static UsbCartSource     g_usbcart_source;

static int usbcartNczCtr(const uint8_t key[16], const uint8_t counter[16],
                      uint64_t offset, void *data, size_t size) {
    uint8_t ctr[16] = {0};
    memcpy(ctr, counter, 8);
    const uint64_t block = offset >> 4;
    for (int i = 0; i < 8; i++) ctr[15-i] = (uint8_t)(block >> (8*i));
    Aes128CtrContext ctx;
    aes128CtrContextCreate(&ctx, key, ctr);
    if (offset & 15) {
        uint8_t skip[16] = {0};
        aes128CtrCrypt(&ctx, skip, skip, (size_t)(offset & 15));
    }
    aes128CtrCrypt(&ctx, data, data, size);
    return 0;
}

/* Exosphère config item ExosphereEmummcType: non-zero when booted on emuMMC. USB Cart Mounter is sysNAND only. */
static bool usbcartIsEmummc(void) {
    if (g_usbcart_emummc < 0) {
        u64 type = 0;
        g_usbcart_emummc = 0;
        if (R_SUCCEEDED(splInitialize())) {
            if (R_SUCCEEDED(splGetConfig((SplConfigItem)65007, &type))) g_usbcart_emummc = type != 0;
            splExit();
        }
        logLine("usbcart: booted on %s", g_usbcart_emummc ? "emuMMC" : "sysNAND");
    }
    return g_usbcart_emummc != 0;
}

static void usbcartSetMessage(const char *msg) {
    snprintf(g_usbcart_status.message, sizeof(g_usbcart_status.message), "%s", msg);
    logLine("usbcart: %s", msg);
}

static void usbcartCardDropLocked(const char *why) {
    waitImageIoLocked();
    if (g_usbcart_layout == NULL) return;
    free(g_usbcart_layout);
    usbcart_container_close(g_usbcart_container);
    g_usbcart_container = NULL;
    memset(&g_usbcart_source, 0, sizeof(g_usbcart_source));
    g_usbcart_layout = NULL;
    g_usbcart_layout_size = 0;
    g_usbcart_generation++;
    g_usbcart_status.inserted = 0;
    g_usbcart_status.generation = g_usbcart_generation;
    usbcartSetMessage(why);
}

/* UsbCartSource over the open image fd (lock held by the caller). */
static int usbcartImageRead(void *user, uint64_t offset, void *buf, size_t size) {
    (void)user;
    waitImageIoLocked();
    if (g_image_fd < 0) return -1;
    const bool unlocked = beginImageIoLocked(g_image_path);
    int result = usbcartImageFileRead(&g_image_file, offset, buf, size, usbcartPhysicalRead);
    if (result) g_last_errno = errno;
    endImageIoLocked(unlocked);
    return result;
}

/* Resolve the mounted filesystem, keeping ums1: distinct from ums10:. */
static u8 usbcartUsbFileSystem(const char *path) {
    const char *colon = strchr(path, ':');
    if (!colon || colon[1] != '/') return 0;
    UsbHsFsDevice devs[16];
    const u32 n = usbHsFsListMountedDevices(devs, 16);
    for (u32 i = 0; i < n; i++) {
        const size_t len = strlen(devs[i].name);
        if (len == (size_t)(colon - path + 1) && strncmp(devs[i].name, path, len) == 0)
            return devs[i].fs_type;
    }
    return 0;
}

static bool usbcartIsSupportedUsbDevice(const char *path) {
    const u8 type = usbcartUsbFileSystem(path);
    return type >= UsbHsFsDeviceFileSystemType_FAT12 && type <= UsbHsFsDeviceFileSystemType_EXT4;
}

/* FatFs chmod uses FAT attribute bits; NTFS/EXT chmod uses POSIX permissions. */
static bool usbcartIsFatDevice(const char *path) {
    const u8 type = usbcartUsbFileSystem(path);
    return type >= UsbHsFsDeviceFileSystemType_FAT12 && type <= UsbHsFsDeviceFileSystemType_exFAT;
}

static bool usbcartHasExtension(const char *path, const char *extension) {
    UsbCartImageName name;
    return usbcartImageName(path, &name) && !strcmp(name.extension, extension);
}

/* Opens `path` as the image (same slot CartMount v1's ams.mitm uses). */
static Result usbcartOpenImageLocked(const char *path) {
    closeImageLocked("replaced by virtual card");
    const bool unlocked = beginImageIoLocked(path);
    const int opened = usbcartImageFileOpen(&g_image_file, path);
    if (opened) g_last_errno = errno;
    endImageIoLocked(unlocked);
    if (opened) return CM_RESULT(CmUsbErr_OpenFailed);
    g_image_fd   = g_image_file.first_fd;
    g_image_size = g_image_file.size;
    snprintf(g_image_path, sizeof(g_image_path), "%s", path);
    const char *colon = strchr(path, ':');
    memset(g_image_device, 0, sizeof(g_image_device));
    memcpy(g_image_device, path, (size_t)(colon - path + 1));
    g_image_generation++;
    return 0;
}

static void usbcartTicketYield(void *user) { (void)user; mutexUnlock(&g_lock); }
static int usbcartTicketResume(void *user) {
    lockState();
    return g_image_generation == *(u32 *)user;
}

/* Insert a card. Lock held by the caller, except while issuing ES IPC. */
static Result usbcartInsertLocked(const char *path) {
    char err[200] = {0};
    Result rc;
    if (g_firmware_unsupported) {
        usbcartSetMessage(USBCART_UNSUPPORTED_FS_MESSAGE);
        return CM_RESULT(UsbCartErr_Firmware);
    }

    usbcartIsEmummc(); /* Card preparation is independent of the boot environment. */
    if (!isUsbPath(path) && !usbcartSdGamesPath(path)) { usbcartSetMessage("Choose a USB image or an image inside sd:/games"); return CM_RESULT(CmUsbErr_BadPath); }
    const bool xci = usbcartHasExtension(path, ".xci") || usbcartHasExtension(path, ".xcz");
    const bool compressed = usbcartHasExtension(path, ".nsz") || usbcartHasExtension(path, ".xcz");
    if (!xci && !usbcartHasExtension(path, ".nsp") && !compressed) {
        usbcartSetMessage("Choose an NSP, NSZ, XCI or XCZ image");
        return CM_RESULT(UsbCartErr_NotNsp);
    }
    if (isUsbPath(path) && !usbcartIsSupportedUsbDevice(path)) { usbcartSetMessage("USB drive unavailable or filesystem unsupported"); return CM_RESULT(UsbCartErr_UnsupportedUsbFs); }

    usbcartCardDropLocked("Replaced by a new card");
    memset(&g_usbcart_status, 0, sizeof(g_usbcart_status));

    rc = usbcartOpenImageLocked(path);
    if (R_FAILED(rc)) { usbcartSetMessage("Cannot open the image: check that all split parts are present and nonempty"); return rc; }

    UsbCartSource src = { .read = usbcartImageRead, .user = NULL, .size = g_image_size };
    UsbCartContainer *container = NULL;
    if (compressed) {
        UsbCartSource raw = src;
        int decoded_xci = 0;
        if (usbcart_container_open(&raw, usbcartNczCtr, &container, &src, &decoded_xci, err, sizeof(err)) || decoded_xci != xci) {
            usbcart_container_close(container);
            closeImageLocked("compressed image failed");
            usbcartSetMessage(err[0] ? err : "Compressed image does not match its extension");
            return CM_RESULT(UsbCartErr_BuildFailed);
        }
    }
    UsbCartBuffer layout;
    const int built = xci ? usbcart_build_xci_layout(&src, path, &layout, err, sizeof(err)) :
                            usbcart_build_nsp_layout(&src, path, &layout, err, sizeof(err));
    if (built != 0) {
        usbcart_container_close(container);
        closeImageLocked("layout failed");
        usbcartSetMessage(err[0] ? err : "Could not build the card");
        return CM_RESULT(UsbCartErr_BuildFailed);
    }
    if (usbcart_layout_validate(layout.data, layout.size, err, sizeof(err)) != 0) {
        usbcart_container_close(container);
        usbcart_buffer_free(&layout);
        closeImageLocked("layout invalid");
        usbcartSetMessage(err);
        return CM_RESULT(UsbCartErr_BuildFailed);
    }
    const UsbCartLayoutHeader *h = (const UsbCartLayoutHeader *)layout.data;

    /* Tickets before the card appears: ns/es must find the title keys when HOME reads the card. */
    UsbCartMountResult mr;
    memset(&mr, 0, sizeof(mr));
    u32 source_generation = g_image_generation;
    if (h->flags & USBCART_FLAG_HAS_TICKETS)
        usbcartImportTicketsYielding(&src, &mr, usbcartTicketYield, usbcartTicketResume, &source_generation);
    if (g_image_generation != source_generation) {
        usbcart_buffer_free(&layout);
        usbcart_container_close(container);
        return CM_RESULT(UsbCartErr_StaleCard);
    }

    /* Installed update / DLC attach to a game card only through HOME's application record (v1). */
    char attached[96] = {0};
    usbcartRefreshApplicationRecord(h->application_id, attached, sizeof(attached));

    g_usbcart_layout      = layout.data;   /* ownership moves to the card */
    g_usbcart_container   = container;
    g_usbcart_source      = src;
    g_usbcart_layout_size = layout.size;
    g_usbcart_generation++;
    g_keep_awake = isUsbPath(path);    /* USB loses power in sleep; MicroSD can sleep normally. */

    g_usbcart_status.inserted           = 1;
    g_usbcart_status.generation         = g_usbcart_generation;
    g_usbcart_status.virtual_size       = h->virtual_size;
    g_usbcart_status.secure_area_offset = h->secure_area_offset;
    g_usbcart_status.application_id     = h->application_id;
    g_usbcart_status.image_size         = g_image_size;
    g_usbcart_status.nca_count          = h->nca_count;
    g_usbcart_status.ticket_count       = h->ticket_count;
    g_usbcart_status.tickets_imported   = mr.tickets_imported;
    g_usbcart_status.tickets_failed     = mr.tickets_failed;
    g_usbcart_status.last_result        = mr.tickets_failed ? mr.last_ticket_result : 0;
    snprintf(g_usbcart_status.path, sizeof(g_usbcart_status.path), "%s", path);

    /* This debug layout used to be written under g_lock. FS must never wait for
     * that lock while cm_usb is issuing SD filesystem IPC. Keep it in memory. */

    char msg[200];
    if (mr.tickets_failed) snprintf(msg, sizeof(msg), "Inserted, but %u ticket(s) failed (0x%x)", mr.tickets_failed, mr.last_ticket_result);
    else if (attached[0])  snprintf(msg, sizeof(msg), "Inserted with installed %s", attached);
    else if (usbcart_last_fixed_count())
        snprintf(msg, sizeof(msg), "Inserted: %u NCA(s), %u converted to card crypto", h->nca_count, usbcart_last_fixed_count());
    else                   snprintf(msg, sizeof(msg), "Inserted: %u NCA(s), %u ticket(s)", h->nca_count, mr.tickets_imported);
    usbcartSetMessage(msg);
    logLine("usbcart: card %s, app %016lx, card size 0x%lx, generation %u", path, h->application_id, h->virtual_size, g_usbcart_generation);
    if (g_usbcart_have_keys)
        logLine("usbcart: %u NCA header(s) converted to card crypto (totals: no ticket %u, personalized %u, no key %u)",
                usbcart_last_fixed_count(), g_usbcart_keys.skipped_no_ticket, g_usbcart_keys.skipped_personalized,
                g_usbcart_keys.skipped_no_key);
    return 0;
}

static void usbcartFillStatus(UsbCartCardStatus *out) {
    *out = g_usbcart_status;
    out->protocol_version = USBCART_PROTOCOL_VERSION;
    out->inserted   = g_usbcart_layout != NULL;
    out->generation = g_usbcart_generation;
    out->emummc     = g_usbcart_emummc > 0;
}

/* ------------------------------------------------------------------ */
/* Commands                                                            */
/* ------------------------------------------------------------------ */

static void cmdUsbCartGetCardStatus(const IpcRequest *req, IpcResponse *resp) {
    if (req->num_out_bufs < 1 || req->out_buf_sizes[0] < sizeof(UsbCartCardStatus)) { resp->rc = CM_RESULT(CmUsbErr_BadArg); return; }
    usbcartIsEmummc();
    lockState();
    usbcartFillStatus((UsbCartCardStatus *)req->out_bufs[0]);
    mutexUnlock(&g_lock);
}

/* A real cartridge in the slot? (FS answers from the hardware while no USB Cart Mounter card is in.) */
static bool usbcartPhysicalCardInserted(void) {
    FsDeviceOperator op;
    if (R_FAILED(fsOpenDeviceOperator(&op))) return false;
    bool inserted = false;
    if (R_FAILED(fsDeviceOperatorIsGameCardInserted(&op, &inserted))) inserted = false;
    fsDeviceOperatorClose(&op);
    return inserted;
}

/* VEGA: the MIG-switch hekate writes "VEGA-MIG" into boot_status.txt; only that FS can
 * put a virtual card over a real cartridge (MIG). Read once per boot. */
static bool usbcartVegaMigBoot(void) {
    static int cached = -1;
    if (cached < 0) {
        char text[256] = {0};
        FILE *f = fopen("sdmc:/config/usbcart/boot_status.txt", "r");
        if (f) { fread(text, 1, sizeof(text) - 1, f); fclose(f); }
        cached = strstr(text, "VEGA-MIG") != NULL;
    }
    return cached == 1;
}

/* Like CartMount v1: eject the current card first and give HOME time to see it go (the FS hook
 * polls cm:ucart twice a second), never compete with a real cartridge, then insert. Returns
 * with g_lock held. */
static Result usbcartInsertLockedChecked(const char *path) {
    if (g_boot_disabled) {
        lockState();
        usbcartSetMessage(USBCART_BOOT_DISABLED_MESSAGE);
        return CM_RESULT(UsbCartErr_BootDisabled);
    }
    if (g_firmware_unsupported) {
        lockState();
        usbcartSetMessage(USBCART_UNSUPPORTED_FS_MESSAGE);
        return CM_RESULT(UsbCartErr_Firmware);
    }
    /* No valid prod.keys, no card: look for it again on every attempt (SD reads, unlocked). */
    const bool keys = usbcartLoadKeys();
    if (!keys) {
        lockState();
        usbcartSetMessage(g_usbcart_keys_message);
        return g_usbcart_keys_rc;
    }
    lockState();
    const bool had = g_usbcart_layout != NULL;
    if (had) {
        usbcartCardDropLocked("Replaced by a new card");
        closeImageLocked("virtual card replaced");
    }
    mutexUnlock(&g_lock);
    if (had) svcSleepThread(1500000000ULL);
    const bool physical = usbcartPhysicalCardInserted();
    lockState();
    if (physical && usbcartVegaMigBoot()) {
        /* VEGA: this boot's FS hides the real cartridge while a virtual card is in. */
        logLine("usbcart: real cartridge in the slot, VEGA MIG switch boot: virtual card covers it");
    } else if (physical) {
        usbcartSetMessage("Remove the game cartridge first");
        logLine("usbcart: insert refused, a game cartridge is in the slot");
        return CM_RESULT(UsbCartErr_PhysicalCard);
    }
    return usbcartInsertLocked(path);
}

static void usbcartCancelQueuedMount(void);

static void cmdUsbCartInsert(const IpcRequest *req, IpcResponse *resp) {
    char path[CM_PATH_MAX];
    if (!copyPathArg(req, 0, path, sizeof(path))) { resp->rc = CM_RESULT(CmUsbErr_BadArg); return; }
    usbcartCancelQueuedMount();
    resp->rc = usbcartInsertLockedChecked(path);
    if (R_FAILED(resp->rc)) g_usbcart_status.last_result = resp->rc;
    if (req->num_out_bufs >= 1 && req->out_buf_sizes[0] >= sizeof(UsbCartCardStatus)) usbcartFillStatus((UsbCartCardStatus *)req->out_bufs[0]);
    mutexUnlock(&g_lock);
    /* Errors are reported in the status buffer; the IPC result stays success so the buffer arrives. */
    if (R_FAILED(resp->rc) && req->num_out_bufs >= 1) resp->rc = 0;
}

static void cmdUsbCartEject(IpcResponse *resp) {
    (void)resp;
    usbcartCancelQueuedMount();
    lockState();
    if (g_usbcart_layout != NULL) {
        usbcartCardDropLocked("Card ejected");
        closeImageLocked("virtual card ejected");
        g_keep_awake = false;
    }
    mutexUnlock(&g_lock);
    remove("sdmc:" USBCART_LAYOUT_PATH);
}

static void cmdUsbCartGetCardInfo(const IpcRequest *req, IpcResponse *resp) {
    if (req->num_out_bufs < 1 || req->out_buf_sizes[0] < sizeof(UsbCartCardInfo)) { resp->rc = CM_RESULT(CmUsbErr_BadArg); return; }
    UsbCartCardInfo *out = (UsbCartCardInfo *)req->out_bufs[0];
    memset(out, 0, sizeof(*out));
    lockState();
    out->generation = g_usbcart_generation;
    if (g_usbcart_layout != NULL) {
        const UsbCartLayoutHeader *h = (const UsbCartLayoutHeader *)g_usbcart_layout;
        out->inserted           = 1;
        out->virtual_size       = h->virtual_size;
        out->secure_area_offset = h->secure_area_offset;
        memcpy(out->card_header, h->card_header, sizeof(out->card_header));
        memcpy(out->card_info,   h->card_info,   sizeof(out->card_info));
        memcpy(out->card_cert,   h->card_cert,   sizeof(out->card_cert));
        memcpy(out->card_id_set, h->card_id_set, sizeof(out->card_id_set));
        out->flags = (h->flags & USBCART_FLAG_ENCRYPTED_CARD_INFO) ? USBCART_CARD_INFO_ENCRYPTED : 0;
    }
    mutexUnlock(&g_lock);
}

static void cmdUsbCartReadCard(const IpcRequest *req, IpcResponse *resp) {
    UsbCartCardReadRequest in;
    if (req->data_size < 12 || req->num_out_bufs < 1) { resp->rc = CM_RESULT(CmUsbErr_BadArg); return; }
    memcpy(&in, req->data, 12);
    u8 *dst = (u8 *)req->out_bufs[0];
    const size_t size = req->out_buf_sizes[0];

    lockState();
    waitImageIoLocked();
    if (g_usbcart_layout == NULL)              { resp->rc = CM_RESULT(UsbCartErr_NoCard);    mutexUnlock(&g_lock); return; }
    if (in.generation != g_usbcart_generation) { resp->rc = CM_RESULT(UsbCartErr_StaleCard); mutexUnlock(&g_lock); return; }
    if (usbcart_layout_read(g_usbcart_layout, &g_usbcart_source, in.offset, dst, size) != 0) {
        resp->rc = CM_RESULT(CmUsbErr_ReadFailed);
        logLine("usbcart: card read failed @0x%llx size 0x%zx (errno %d)", (unsigned long long)in.offset, size, g_last_errno);
    }
    mutexUnlock(&g_lock);
}

/* ------------------------------------------------------------------ */
/* Auto-mount at boot                                                  */
/* ------------------------------------------------------------------ */

static Thread g_usbcart_auto_thread;

static void usbcartAutoMountThread(void *arg) {
    (void)arg;
    if (g_firmware_unsupported || g_boot_disabled) return;
    char path[CM_PATH_MAX] = {0};
    FILE *f = fopen(USBCART_AUTOMOUNT_PATH, "rb");
    if (!f) return;
    const size_t n = fread(path, 1, sizeof(path) - 1, f);
    fclose(f);
    path[n] = 0;
    char *nl = strpbrk(path, "\r\n");
    if (nl) *nl = 0;
    if (!path[0]) return;
    usbcartIsEmummc();
    logLine("usbcart: auto-mount waiting for %s", path);

    /* The drive can take a while to show up: poll once a second for up to 10 minutes (like v1). */
    for (int i = 0; i < 600; i++) {
        svcSleepThread(1000000000ULL);
        if (isUsbPath(path) && usbHsFsGetMountedDeviceCount() == 0) continue;
        struct stat st;
        if (stat(path, &st) != 0) continue;
        lockState();
        const bool busy = g_usbcart_layout != NULL;
        mutexUnlock(&g_lock);
        Result rc = 0;
        if (busy) {
            lockState();
        } else {
            rc = usbcartInsertLockedChecked(path);
            if (R_FAILED(rc)) g_usbcart_status.last_result = rc;
        }
        mutexUnlock(&g_lock);
        logLine("usbcart: auto-mount %s: %s (0x%x)", path, busy ? "card already inserted" : R_SUCCEEDED(rc) ? "inserted" : "failed", rc);
        return;
    }
    logLine("usbcart: auto-mount gave up, %s never appeared", path);
}

static void usbcartStartAutoMount(void) {
    if (R_SUCCEEDED(threadCreate(&g_usbcart_auto_thread, usbcartAutoMountThread, NULL, NULL, 0x4000, 0x3B, -2))) {
        threadStart(&g_usbcart_auto_thread);
    }
}

/* ------------------------------------------------------------------ */
/* Sleep: eject USB cards; preserve MicroSD cards                       */
/* ------------------------------------------------------------------ */
/* USB loses power in sleep, so a USB card would be gone on wake anyway: eject it cleanly.
 * MicroSD cards stay mounted through sleep; all cards are dropped for shutdown.
 * Our psc module depends on FS and USB, so psc tells us before either goes down. */
#define USBCART_PSC_MODULE_ID ((PscPmModuleId)0x7C)
static Thread g_usbcart_sleep_thread;

static void usbcartSleepThread(void *arg) {
    (void)arg;
    Result rc = pscmInitialize();
    PscPmModule module;
    const u32 deps[] = { PscPmModuleId_Fs, PscPmModuleId_Usb };
    if (R_SUCCEEDED(rc)) rc = pscmGetPmModule(&module, USBCART_PSC_MODULE_ID, deps, sizeof(deps) / sizeof(deps[0]), true);
    if (R_FAILED(rc)) { logLine("usbcart: sleep watch unavailable (0x%x)", rc); return; }
    for (;;) {
        if (R_FAILED(eventWait(&module.event, UINT64_MAX))) continue;
        PscPmState state;
        u32 flags;
        if (R_FAILED(pscPmModuleGetRequest(&module, &state, &flags))) continue;
        if (state == PscPmState_ReadySleep || state == PscPmState_ReadyShutdown) {
            lockState();
            const bool had = g_usbcart_layout != NULL &&
                             (state == PscPmState_ReadyShutdown || isUsbPath(g_image_path));
            if (had) {
                usbcartCardDropLocked(state == PscPmState_ReadySleep ? "Ejected for sleep" : "Ejected for shutdown");
                closeImageLocked("console sleeping");
                g_keep_awake = false;
            }
            mutexUnlock(&g_lock);
            if (had) {
                logLine("usbcart: virtual card ejected (%s)", state == PscPmState_ReadySleep ? "sleep" : "shutdown");
                svcSleepThread(700000000ULL); /* let the FS hook see it (polls every 0.5 s) */
            }
        }
        pscPmModuleAcknowledge(&module, state);
    }
}

static void usbcartStartSleepWatch(void) {
    if (R_SUCCEEDED(threadCreate(&g_usbcart_sleep_thread, usbcartSleepThread, NULL, NULL, 0x4000, 0x2C, -2)))
        threadStart(&g_usbcart_sleep_thread);
}
