/* Services a port runs without: DirectPlay and Winsock networking, video-for-Windows
 * playback, printing and the print dialog. Each function answers the way Windows does
 * when the service is present but has nothing to offer (no network providers, no codecs,
 * no printer), so a game takes its own "not available" path. */
#include "win32.h"

#define DPX "dplayx.dll"
#define WS "wsock32.dll"
#define VFW "msvfw32.dll"
#define CDLG "comdlg32.dll"
#define G32 "gdi32.dll"

#define DPERR_UNAVAILABLE 0x8877010Eu
#define WSAHOST_NOT_FOUND 11001u
#define SP_ERROR 0xffffffffu

static void log_once(const char *what, int *done) {
    if (*done) return;
    *done = 1;
    log_event("offline", "{\"service\":\"%s\"}", jesc(what));
}

/* ------------------------------------------------------------------ DirectPlay */

static int g_dp_logged;

/* No service provider can be created: DPERR_UNAVAILABLE, and no object. */
WINAPI_FN(DirectPlayCreate) {
    log_once("directplay", &g_dp_logged);
    if (ARG(1)) W32(ARG(1), 0);
    RET(3, DPERR_UNAVAILABLE);
}

WINAPI_FN(DirectPlayLobbyCreateA) {
    log_once("directplay", &g_dp_logged);
    if (ARG(1)) W32(ARG(1), 0);
    RET(5, DPERR_UNAVAILABLE);
}

/* Enumeration succeeds and lists no service providers. */
WINAPI_FN(DirectPlayEnumerateA) {
    log_once("directplay", &g_dp_logged);
    RET(2, 0);
}

/* ------------------------------------------------------------------ Winsock
 *
 * Startup and cleanup succeed; the only host is this machine, named "localhost", with no
 * network address other than loopback. */

static uint32_t g_ws_error;
static int g_ws_logged;

WINAPI_FN(WSAStartup) {
    log_once("winsock", &g_ws_logged);
    uint32_t ver = ARG(0) & 0xffffu, data = ARG(1);
    if (data) {
        memset(HP(data), 0, 400);
        W16(data, (uint16_t)ver);           /* wVersion */
        W16(data + 2, 0x0101);              /* wHighVersion */
        snprintf((char *)HP(data + 4), 257, "%s", "Animus Winsock");
        snprintf((char *)HP(data + 261), 129, "%s", "Running");
        W16(data + 390, 32);                /* iMaxSockets */
        W16(data + 392, 512);               /* iMaxUdpDg */
    }
    RET(2, 0);
}

WINAPI_FN(WSACleanup) { RET(0, 0); }
WINAPI_FN(WSAGetLastError) { RET(0, g_ws_error); }

WINAPI_FN(gethostname) {
    const char *name = "localhost";
    if (!ARG(0) || ARG(1) <= strlen(name)) { g_ws_error = 10014; RET(2, 0xffffffffu); }
    snprintf((char *)HP(ARG(0)), ARG(1), "%s", name);
    RET(2, 0);
}

/* A hostent for "localhost" at 127.0.0.1, in guest memory made once. */
static uint32_t localhost_entry(void) {
    static uint32_t he;
    if (he) return he;
    uint32_t m = misc_alloc(64);
    snprintf((char *)HP(m + 32), 16, "%s", "localhost");
    W32(m + 20, 0);                         /* aliases: empty list */
    W32(m + 24, m + 48);                    /* address list: one address, then 0 */
    W32(m + 28, 0);
    W8(m + 48, 127); W8(m + 49, 0); W8(m + 50, 0); W8(m + 51, 1);
    W32(m, m + 32);                         /* h_name */
    W32(m + 4, m + 20);                     /* h_aliases */
    W16(m + 8, 2);                          /* AF_INET */
    W16(m + 10, 4);
    W32(m + 12, m + 24);                    /* h_addr_list */
    he = m;
    return he;
}

WINAPI_FN(gethostbyname) {
    const char *name = ARG(0) ? GSTR(ARG(0)) : "";
    if (!strcmp(name, "localhost") || !name[0]) RET(1, localhost_entry());
    g_ws_error = WSAHOST_NOT_FOUND;
    RET(1, 0);
}

WINAPI_FN(gethostbyaddr) {
    g_ws_error = WSAHOST_NOT_FOUND;
    RET(3, 0);
}

/* ------------------------------------------------------------------ video for Windows */

static int g_vfw_logged;

/* No installed compressors. */
WINAPI_FN(ICInfo) {
    log_once("video codecs", &g_vfw_logged);
    RET(3, 0);
}

/* The MCI video window cannot be created. */
WINAPI_FN(MCIWndCreateA) {
    log_once("video window", &g_vfw_logged);
    RET(4, 0);
}

/* ------------------------------------------------------------------ printing */

/* The print dialog closes as if the user cancelled it. */
WINAPI_FN(PrintDlgA) { RET(1, 0); }
WINAPI_FN(CommDlgExtendedError) { RET(0, 0); }

/* There is no printer to start a job on. */
WINAPI_FN(StartDocA) { RET(2, SP_ERROR); }
WINAPI_FN(StartPage) { RET(1, SP_ERROR); }
WINAPI_FN(EndPage) { RET(1, SP_ERROR); }
WINAPI_FN(EndDoc) { RET(1, SP_ERROR); }
WINAPI_FN(AbortDoc) { RET(1, SP_ERROR); }

TABLE(offline_imports,
    IMPORT(DPX, DirectPlayCreate), IMPORT(DPX, DirectPlayLobbyCreateA), IMPORT(DPX, DirectPlayEnumerateA),
    IMPORT(WS, WSAStartup), IMPORT(WS, WSACleanup), IMPORT(WS, WSAGetLastError), IMPORT(WS, gethostname),
    IMPORT(WS, gethostbyname), IMPORT(WS, gethostbyaddr),
    IMPORT("ws2_32.dll", WSAStartup), IMPORT("ws2_32.dll", WSACleanup), IMPORT("ws2_32.dll", WSAGetLastError),
    IMPORT("ws2_32.dll", gethostname), IMPORT("ws2_32.dll", gethostbyname),
    IMPORT(VFW, ICInfo), IMPORT(VFW, MCIWndCreateA),
    IMPORT(CDLG, PrintDlgA), IMPORT(CDLG, CommDlgExtendedError),
    IMPORT(G32, StartDocA), IMPORT(G32, StartPage), IMPORT(G32, EndPage), IMPORT(G32, EndDoc), IMPORT(G32, AbortDoc),
)
