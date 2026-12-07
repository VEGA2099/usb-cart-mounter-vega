/*
 * ucart-launch: autolanzador de cartuchos virtuales para USB Cart Mounter.
 *
 * Cada icono del HOME (forwarder) apunta a una copia de este NRO, por ejemplo
 *   sdmc:/switch/ucart-launch/MarioKart8.nro
 * y a su lado hay un archivo de texto con la ruta del juego:
 *   sdmc:/switch/ucart-launch/MarioKart8.txt  ->  sdmc:/games/Mario Kart 8 Deluxe.xci
 * (tambien acepta rutas USB tal como las muestra el overlay, p. ej. ums0:/Juegos/X.xci)
 *
 * Al abrirlo: pide a cm_usb montar ese juego como cartucho virtual (como SX OS),
 * espera a que el sistema lo vea y lo arranca. Si otro cartucho virtual estaba
 * montado, lo expulsa primero.
 *
 * Usa la IPC publica de USB Cart Mounter (cm:usb, comandos 16-18). GPL-3.0.
 */
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>
#include "usbcart_ipc.h"

#define MAX_LINE 0x300

static PadState g_pad;

static void Show(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    consoleUpdate(NULL);
}

static void WaitExit(void) {
    Show("\nPresiona + para salir.\n");
    while (appletMainLoop()) {
        padUpdate(&g_pad);
        if (padGetButtonsDown(&g_pad) & (HidNpadButton_Plus | HidNpadButton_B)) break;
        svcSleepThread(16000000ULL);
    }
}

static Result OpenUsb(Service *s) {
    return smGetService(s, CM_USB_SERVICE_NAME);
}

static Result CardStatus(UsbCartCardStatus *out) {
    Service s;
    Result rc = OpenUsb(&s);
    if (R_FAILED(rc)) return rc;
    memset(out, 0, sizeof(*out));
    rc = serviceDispatch(&s, UsbCartCmd_GetCardStatus,
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
        .buffers      = { { out, sizeof(*out) } },
    );
    serviceClose(&s);
    return rc;
}

static Result CardInsert(const char *path, UsbCartCardStatus *out) {
    Service s;
    Result rc = OpenUsb(&s);
    if (R_FAILED(rc)) return rc;
    memset(out, 0, sizeof(*out));
    rc = serviceDispatch(&s, UsbCartCmd_Insert,
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In, SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
        .buffers      = { { path, strlen(path) + 1 }, { out, sizeof(*out) } },
    );
    serviceClose(&s);
    return rc;
}

static Result CardEject(void) {
    Service s;
    Result rc = OpenUsb(&s);
    if (R_FAILED(rc)) return rc;
    rc = serviceDispatch(&s, UsbCartCmd_Eject);
    serviceClose(&s);
    return rc;
}

static void Trim(char *s) {
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t')) s[--n] = 0;
    char *p = s;
    while (*p == ' ' || *p == '\t' || (unsigned char)*p == 0xEF || (unsigned char)*p == 0xBB || (unsigned char)*p == 0xBF) p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
}

/* Ruta del juego: argv[1] si viene, si no <mi_nombre>.txt al lado del NRO. */
static bool GetGamePath(int argc, char **argv, char *out, size_t cap) {
    if (argc > 1 && argv[1] && argv[1][0]) {
        snprintf(out, cap, "%s", argv[1]);
        Trim(out);
        return out[0] != 0;
    }
    if (argc < 1 || !argv[0] || !argv[0][0]) return false;
    char cfg[MAX_LINE];
    snprintf(cfg, sizeof(cfg), "%s", argv[0]);
    char *dot = strrchr(cfg, '.');
    if (dot && strcasecmp(dot, ".nro") == 0) *dot = 0;
    strncat(cfg, ".txt", sizeof(cfg) - strlen(cfg) - 1);
    FILE *f = fopen(cfg, "rb");
    if (!f) { Show("No encontre el archivo de configuracion:\n  %s\n", cfg); return false; }
    out[0] = 0;
    char line[MAX_LINE];
    while (fgets(line, sizeof(line), f)) {
        Trim(line);
        if (!line[0] || line[0] == '#' || line[0] == ';') continue;
        snprintf(out, cap, "%s", line);
        break;
    }
    fclose(f);
    return out[0] != 0;
}

int main(int argc, char **argv) {
    consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&g_pad);

    Show("USB Cart Mounter - autolanzador (VEGA)\n\n");

    char path[MAX_LINE];
    if (!GetGamePath(argc, argv, path, sizeof(path))) {
        Show("No hay juego configurado para este icono.\n");
        WaitExit(); consoleExit(NULL); return 0;
    }
    Show("Juego: %s\n\n", path);

    UsbCartCardStatus st;
    Result rc = CardStatus(&st);
    if (R_FAILED(rc)) {
        Show("El servicio del cartucho virtual (cm_usb) no responde (0x%x).\n"
             "Arranca con la entrada de Hekate 'CARTUCHO VIRTUAL' y revisa\n"
             "que 'Storage service (cm_usb)' este encendido en el overlay.\n", rc);
        WaitExit(); consoleExit(NULL); return 0;
    }

    bool same = st.inserted && strcmp(st.path, path) == 0;
    if (st.inserted && !same) {
        Show("Expulsando el cartucho virtual anterior...\n");
        CardEject();
        for (int i = 0; i < 40; i++) {
            svcSleepThread(250000000ULL);
            if (R_SUCCEEDED(CardStatus(&st)) && !st.inserted) break;
        }
        svcSleepThread(1500000000ULL); /* que el sistema registre la salida */
    }

    if (!same) {
        Show("Montando cartucho virtual...\n");
        rc = CardInsert(path, &st);
        if (R_FAILED(rc)) {
            Show("No se pudo montar (0x%x).\n%s\n", rc, st.message);
            WaitExit(); consoleExit(NULL); return 0;
        }
        u32 waited = 0;
        while (waited < 120) {
            if (R_SUCCEEDED(CardStatus(&st)) && st.inserted && st.application_id) break;
            if (st.last_result && !st.inserted && waited > 8) break;
            svcSleepThread(500000000ULL);
            waited++;
            if ((waited % 4) == 0) Show(".");
        }
        Show("\n");
        if (!st.inserted || !st.application_id) {
            Show("El juego no quedo montado (0x%x).\n%s\n", st.last_result, st.message);
            WaitExit(); consoleExit(NULL); return 0;
        }
    }

    const u64 app_id = st.application_id;
    Show("Montado: %016lX\n", app_id);

    if (appletGetAppletType() != AppletType_Application && appletGetAppletType() != AppletType_SystemApplication) {
        Show("\nEl cartucho ya esta puesto. Como abriste esto desde el Album,\n"
             "no puedo arrancarlo solo: ve al HOME y abre el juego.\n");
        WaitExit(); consoleExit(NULL); return 0;
    }

    /* Dar tiempo a que HOME/ns lean el cartucho nuevo antes de pedir el arranque. */
    Show("Arrancando...\n");
    svcSleepThread(same ? 300000000ULL : 2500000000ULL);
    for (int i = 0; i < 10; i++) {
        rc = appletRequestLaunchApplication(app_id, NULL);
        if (R_SUCCEEDED(rc)) { consoleExit(NULL); return 0; }
        svcSleepThread(1000000000ULL);
    }
    Show("No se pudo arrancar automaticamente (0x%x).\n"
         "El cartucho ya esta montado: abrelo desde el HOME.\n", rc);
    WaitExit();
    consoleExit(NULL);
    return 0;
}
