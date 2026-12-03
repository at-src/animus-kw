/* Services a port runs without: DirectPlay and Winsock networking, video-for-Windows
 * playback, printing and the print dialog. Each function answers the way Windows does
 * when the service is present but has nothing to offer (no network providers, no codecs,
 * no printer), so a game takes its own "not available" path. */
#include "com.h"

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

/* ------------------------------------------------------------------ DirectPlay
 *
 * DirectPlay objects that exist and answer, with no service provider behind them:
 * DirectPlayCreate with no provider GUID (or GUID_NULL) gives an uninitialized object, as
 * DirectX 6 does, and a named provider is DPERR_UNAVAILABLE. Enumerations list nothing,
 * connecting is unavailable, and every session call reports that no session is open. The
 * lobby says the game was not started from a lobby. Games use creating these objects to
 * check for DirectX 6, so the objects must exist even though nothing can connect. */

#define DPERR_UNINITIALIZED 0x887700BEu
#define DPERR_NOTLOBBIED 0x887703F2u
#define DP_OK 0u

typedef struct DPlay { int refs; int lobby; } DPlay;

static uint32_t g_vt_dp1, g_vt_dp4, g_vt_lobby;
static void dp_init(void);

static void dp_AddRef(Cpu *c) { DPlay *d = com_host(ARG(0)); RET(1, d ? (uint32_t)++d->refs : 0); }
static void dp_Release(Cpu *c) { DPlay *d = com_host(ARG(0)); RET(1, d ? (uint32_t)(--d->refs < 0 ? 0 : d->refs) : 0); }

/* Every later DirectPlay interface (2, 3, 4, A and W) extends the one before it, so the
 * version 4 vtable answers for all of them. */
static void dp_QueryInterface(Cpu *c) {
    DPlay *d = com_host(ARG(0));
    if (!d || !ARG(2)) RET(3, E_INVALIDARG);
    d->refs++;
    W32(ARG(2), com_object(d->lobby ? g_vt_lobby : g_vt_dp4, d));
    log_event("dplay", "{\"query_interface\":\"%08x\"}", R32(ARG(1)));
    RET(3, S_OK);
}

/* Enumerations succeed and call back for nothing. */
static void dp_EnumConnections(Cpu *c) { RET(5, DP_OK); }
static void dp_Enum5(Cpu *c) { RET(5, DP_OK); }   /* EnumGroups, EnumPlayers */
static void dp_Enum6(Cpu *c) { RET(6, DP_OK); }   /* EnumGroupPlayers, EnumGroupsInGroup */
static void dp_EnumSessions(Cpu *c) { RET(6, DPERR_UNINITIALIZED); }
static void dp_InitializeConnection(Cpu *c) { RET(3, DPERR_UNAVAILABLE); }
static void dp_Initialize(Cpu *c) { RET(2, DPERR_UNAVAILABLE); }
static void dp_Close(Cpu *c) { RET(1, DP_OK); }
static void dp_GetMessageCount(Cpu *c) { if (ARG(2)) W32(ARG(2), 0); RET(3, DP_OK); }

/* No session is open, so anything that needs one says so. One per argument count. */
static void dp_none2(Cpu *c) { RET(2, DPERR_UNINITIALIZED); }
static void dp_none3(Cpu *c) { RET(3, DPERR_UNINITIALIZED); }
static void dp_none4(Cpu *c) { RET(4, DPERR_UNINITIALIZED); }
static void dp_none5(Cpu *c) { RET(5, DPERR_UNINITIALIZED); }
static void dp_none6(Cpu *c) { RET(6, DPERR_UNINITIALIZED); }
static void dp_none7(Cpu *c) { RET(7, DPERR_UNINITIALIZED); }
static void dp_none10(Cpu *c) { RET(10, DPERR_UNINITIALIZED); }

/* The lobby: not started from one, no registered applications, no providers to address. */
static void lb_GetConnectionSettings(Cpu *c) { RET(4, DPERR_NOTLOBBIED); }
static void lb_EnumLocalApplications(Cpu *c) { RET(4, DP_OK); }
static void lb_EnumAddressTypes(Cpu *c) { RET(5, DP_OK); }
static void lb_EnumAddress(Cpu *c) { RET(5, DP_OK); }
static void lb_unavailable2(Cpu *c) { RET(2, DPERR_UNAVAILABLE); }
static void lb_unavailable3(Cpu *c) { RET(3, DPERR_UNAVAILABLE); }
static void lb_unavailable4(Cpu *c) { RET(4, DPERR_UNAVAILABLE); }
static void lb_unavailable5(Cpu *c) { RET(5, DPERR_UNAVAILABLE); }
static void lb_unavailable6(Cpu *c) { RET(6, DPERR_UNAVAILABLE); }
static void lb_unavailable7(Cpu *c) { RET(7, DPERR_UNAVAILABLE); }

#define DM(name, fn) { name, fn }

static void dp_init(void) {
    if (g_vt_dp1) return;
    static const ComMethod v1[] = {
        DM("QueryInterface", dp_QueryInterface), DM("AddRef", dp_AddRef), DM("Release", dp_Release),
        DM("AddPlayerToGroup", dp_none3), DM("Close", dp_Close), DM("CreatePlayer", dp_none5),
        DM("CreateGroup", dp_none3), DM("DeletePlayerFromGroup", dp_none3), DM("DestroyPlayer", dp_none2),
        DM("DestroyGroup", dp_none2), DM("EnableNewPlayers", dp_none2), DM("EnumGroupPlayers", dp_Enum5),
        DM("EnumGroups", dp_Enum5), DM("EnumPlayers", dp_Enum5), DM("EnumSessions", dp_EnumSessions),
        DM("GetCaps", dp_none2), DM("GetMessageCount", dp_GetMessageCount), DM("GetPlayerCaps", dp_none3),
        DM("GetPlayerName", dp_none6), DM("Initialize", dp_Initialize), DM("Open", dp_none2),
        DM("Receive", dp_none6), DM("SaveSession", dp_none2), DM("Send", dp_none6), DM("SetPlayerName", dp_none4),
    };
    g_vt_dp1 = com_vtable("IDirectPlay", v1, (int)(sizeof v1 / sizeof v1[0]));
    static const ComMethod v4[] = {
        DM("QueryInterface", dp_QueryInterface), DM("AddRef", dp_AddRef), DM("Release", dp_Release),
        DM("AddPlayerToGroup", dp_none3), DM("Close", dp_Close), DM("CreateGroup", dp_none6),
        DM("CreatePlayer", dp_none7), DM("DeletePlayerFromGroup", dp_none3), DM("DestroyGroup", dp_none2),
        DM("DestroyPlayer", dp_none2), DM("EnumGroupPlayers", dp_Enum6), DM("EnumGroups", dp_Enum5),
        DM("EnumPlayers", dp_Enum5), DM("EnumSessions", dp_EnumSessions), DM("GetCaps", dp_none3),
        DM("GetGroupData", dp_none5), DM("GetGroupName", dp_none4), DM("GetMessageCount", dp_GetMessageCount),
        DM("GetPlayerAddress", dp_none4), DM("GetPlayerCaps", dp_none4), DM("GetPlayerData", dp_none5),
        DM("GetPlayerName", dp_none4), DM("GetSessionDesc", dp_none3), DM("Initialize", dp_Initialize),
        DM("Open", dp_none3), DM("Receive", dp_none6), DM("Send", dp_none6), DM("SetGroupData", dp_none5),
        DM("SetGroupName", dp_none4), DM("SetPlayerData", dp_none5), DM("SetPlayerName", dp_none4),
        DM("SetSessionDesc", dp_none3),
        DM("AddGroupToGroup", dp_none3), DM("CreateGroupInGroup", dp_none7), DM("DeleteGroupFromGroup", dp_none3),
        DM("EnumConnections", dp_EnumConnections), DM("EnumGroupsInGroup", dp_Enum6),
        DM("GetGroupConnectionSettings", dp_none5), DM("InitializeConnection", dp_InitializeConnection),
        DM("SecureOpen", dp_none5), DM("SendChatMessage", dp_none5), DM("SetGroupConnectionSettings", dp_none4),
        DM("StartSession", dp_none3), DM("GetGroupFlags", dp_none3), DM("GetGroupParent", dp_none3),
        DM("GetPlayerAccount", dp_none5), DM("GetPlayerFlags", dp_none3),
        DM("GetGroupOwner", dp_none3), DM("SetGroupOwner", dp_none3), DM("SendEx", dp_none10),
        DM("GetMessageQueue", dp_none6), DM("CancelMessage", dp_none3), DM("CancelPriority", dp_none4),
    };
    g_vt_dp4 = com_vtable("IDirectPlay4", v4, (int)(sizeof v4 / sizeof v4[0]));
    static const ComMethod lb[] = {
        DM("QueryInterface", dp_QueryInterface), DM("AddRef", dp_AddRef), DM("Release", dp_Release),
        DM("Connect", lb_unavailable4), DM("CreateAddress", lb_unavailable7), DM("EnumAddress", lb_EnumAddress),
        DM("EnumAddressTypes", lb_EnumAddressTypes), DM("EnumLocalApplications", lb_EnumLocalApplications),
        DM("GetConnectionSettings", lb_GetConnectionSettings), DM("ReceiveLobbyMessage", lb_unavailable6),
        DM("RunApplication", lb_unavailable5), DM("SendLobbyMessage", lb_unavailable5),
        DM("SetConnectionSettings", lb_unavailable4), DM("SetLobbyMessageEvent", lb_unavailable4),
        DM("CreateCompoundAddress", lb_unavailable5),
        DM("ConnectEx", lb_unavailable5), DM("RegisterApplication", lb_unavailable3),
        DM("UnregisterApplication", lb_unavailable3), DM("WaitForConnectionSettings", lb_unavailable2),
    };
    g_vt_lobby = com_vtable("IDirectPlayLobby3", lb, (int)(sizeof lb / sizeof lb[0]));
}

static uint32_t dp_new(int lobby, int v1) {
    dp_init();
    DPlay *d = calloc(1, sizeof *d);
    d->refs = 1;
    d->lobby = lobby;
    return com_object(lobby ? g_vt_lobby : v1 ? g_vt_dp1 : g_vt_dp4, d);
}

static int is_null_guid(uint32_t g) {
    if (!g) return 1;
    for (int i = 0; i < 16; i++) if (R8(g + (uint32_t)i)) return 0;
    return 1;
}

static int g_dp_logged;

WINAPI_FN(DirectPlayCreate) {
    log_once("directplay", &g_dp_logged);
    if (!ARG(1)) RET(3, E_INVALIDARG);
    if (!is_null_guid(ARG(0))) { W32(ARG(1), 0); RET(3, DPERR_UNAVAILABLE); }
    W32(ARG(1), dp_new(0, 1));
    RET(3, DP_OK);
}

WINAPI_FN(DirectPlayLobbyCreateA) {
    log_once("directplay", &g_dp_logged);
    if (!ARG(1)) RET(5, E_INVALIDARG);
    W32(ARG(1), dp_new(1, 0));
    RET(5, DP_OK);
}

/* Enumeration succeeds and lists no service providers. */
WINAPI_FN(DirectPlayEnumerateA) {
    log_once("directplay", &g_dp_logged);
    RET(2, DP_OK);
}

static uint32_t dp_factory(Cpu *c, const uint8_t *clsid, const uint8_t *iid, uint32_t *out) {
    (void)c; (void)iid;
    uint8_t lobby[16];
    guid_parse("2FE8F810-B2A5-11D0-A787-0000F803ABFC", lobby);
    *out = dp_new(memcmp(clsid, lobby, 16) == 0, 0);
    return S_OK;
}

void dplay_register(void) {
    uint8_t clsid[16];
    guid_parse("D1EB6D20-8923-11D0-9D97-00A0C90A43CB", clsid);
    com_register_class(clsid, dp_factory, "DirectPlay");
    guid_parse("2FE8F810-B2A5-11D0-A787-0000F803ABFC", clsid);
    com_register_class(clsid, dp_factory, "DirectPlayLobby");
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
