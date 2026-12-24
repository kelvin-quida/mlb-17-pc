#include "hle/dialogs_aux.h"
#include "core/orbis_error.h"
#include "core/platform.h"

#include <string.h>

static int32_t g_msg_status = ORBIS_DIALOG_STATUS_NONE;
static int32_t g_err_status = ORBIS_DIALOG_STATUS_NONE;
static int32_t g_ime_status = ORBIS_DIALOG_STATUS_NONE;
static int32_t g_sd_status  = ORBIS_DIALOG_STATUS_NONE;
static int32_t g_gcd_status = ORBIS_DIALOG_STATUS_NONE;
static int32_t g_usb_status = ORBIS_DIALOG_STATUS_NONE;

static PS4_ABI int32_t dlg_ok(void) { return ORBIS_OK; }

/* MsgDialog */
static PS4_ABI int32_t msg_init(void) { g_msg_status = ORBIS_DIALOG_STATUS_INITIALIZED; return ORBIS_OK; }
static PS4_ABI int32_t msg_open(const void *p) { (void)p; g_msg_status = ORBIS_DIALOG_STATUS_FINISHED; return ORBIS_OK; }
static PS4_ABI int32_t msg_update(void) { return g_msg_status; }
static PS4_ABI int32_t msg_term(void) { g_msg_status = ORBIS_DIALOG_STATUS_NONE; return ORBIS_OK; }

/* ErrorDialog */
static PS4_ABI int32_t err_init(void) { g_err_status = ORBIS_DIALOG_STATUS_INITIALIZED; return ORBIS_OK; }
static PS4_ABI int32_t err_open(const void *p) { (void)p; g_err_status = ORBIS_DIALOG_STATUS_FINISHED; return ORBIS_OK; }
static PS4_ABI int32_t err_update(void) { return g_err_status; }
static PS4_ABI int32_t err_term(void) { g_err_status = ORBIS_DIALOG_STATUS_NONE; return ORBIS_OK; }

/* ImeDialog */
static PS4_ABI int32_t ime_init(const void *p, void *q) { (void)p; (void)q; g_ime_status = ORBIS_DIALOG_STATUS_FINISHED; return ORBIS_OK; }
static PS4_ABI int32_t ime_status(void) { return g_ime_status; }
static PS4_ABI int32_t ime_result(int32_t *res) {
    if (res) *res = ORBIS_DIALOG_RESULT_USER_CANCELED;
    return ORBIS_OK;
}
static PS4_ABI int32_t ime_abort(void) { g_ime_status = ORBIS_DIALOG_STATUS_FINISHED; return ORBIS_OK; }
static PS4_ABI int32_t ime_term(void) { g_ime_status = ORBIS_DIALOG_STATUS_NONE; return ORBIS_OK; }

/* SaveDataDialog */
static PS4_ABI int32_t sd_dlg_init(void) { g_sd_status = ORBIS_DIALOG_STATUS_INITIALIZED; return ORBIS_OK; }
static PS4_ABI int32_t sd_dlg_open(const void *p) { (void)p; g_sd_status = ORBIS_DIALOG_STATUS_FINISHED; return ORBIS_OK; }
static PS4_ABI int32_t sd_dlg_update(void) { return g_sd_status; }
static PS4_ABI int32_t sd_dlg_close(const void *p) { (void)p; g_sd_status = ORBIS_DIALOG_STATUS_FINISHED; return ORBIS_OK; }
static PS4_ABI int32_t sd_dlg_progress(int32_t target, uint32_t rate) { (void)target; (void)rate; return ORBIS_OK; }
static PS4_ABI int32_t sd_dlg_result(int32_t *res) {
    if (res) { res[0] = 0; res[1] = ORBIS_DIALOG_RESULT_USER_CANCELED; }
    return ORBIS_OK;
}
static PS4_ABI int32_t sd_dlg_term(void) { g_sd_status = ORBIS_DIALOG_STATUS_NONE; return ORBIS_OK; }

/* GameCustomDataDialog */
static PS4_ABI int32_t gcd_init(void) { g_gcd_status = ORBIS_DIALOG_STATUS_INITIALIZED; return ORBIS_OK; }
static PS4_ABI int32_t gcd_open(const void *p) { (void)p; g_gcd_status = ORBIS_DIALOG_STATUS_FINISHED; return ORBIS_OK; }
static PS4_ABI int32_t gcd_update(void) { return g_gcd_status; }
static PS4_ABI int32_t gcd_close(void) { g_gcd_status = ORBIS_DIALOG_STATUS_FINISHED; return ORBIS_OK; }
static PS4_ABI int32_t gcd_term(void) { g_gcd_status = ORBIS_DIALOG_STATUS_NONE; return ORBIS_OK; }

/* UsbStorageDialog */
static PS4_ABI int32_t usbd_init(void) { g_usb_status = ORBIS_DIALOG_STATUS_INITIALIZED; return ORBIS_OK; }
static PS4_ABI int32_t usbd_open(const void *p) { (void)p; g_usb_status = ORBIS_DIALOG_STATUS_FINISHED; return ORBIS_OK; }
static PS4_ABI int32_t usbd_update(void) { return g_usb_status; }
static PS4_ABI int32_t usbd_result(int32_t *res) {
    if (res) *res = ORBIS_DIALOG_RESULT_USER_CANCELED;
    return ORBIS_OK;
}
static PS4_ABI int32_t usbd_term(void) { g_usb_status = ORBIS_DIALOG_STATUS_NONE; return ORBIS_OK; }

/* UsbStorage (reports 0 devices connected) */
static PS4_ABI int32_t usb_get_list(uint32_t *ids, uint32_t max_num, uint32_t *out_num) {
    (void)ids; (void)max_num;
    if (out_num) *out_num = 0u;
    return ORBIS_OK;
}
static PS4_ABI int32_t usb_is_exist(uint32_t id) { (void)id; return 0; }
static PS4_ABI int32_t usb_no_device(void) { return ORBIS_KERNEL_ERROR_ENOENT; }

/* ContentExport / VideoRecording / Hmd (unavailable on PC) */
static PS4_ABI int32_t aux_unavailable(void) { return ORBIS_KERNEL_ERROR_EOPNOTSUPP; }

size_t hle_register_dialogs_aux_symbols(NidRegistry *reg) {
    if (!reg) return 0;
    struct { const char *mod; const char *lib; const char *nid; const char *name; void *fn; } defs[] = {
        /* libSceCommonDialog (1) */
        { "libSceCommonDialog", "libSceCommonDialog", "uoUpLGNkygk", "sceCommonDialogInitialize", (void *)&dlg_ok },
        /* libSceMsgDialog (4) */
        { "libSceMsgDialog", "libSceMsgDialog", "lDqxaY1UbEo", "sceMsgDialogInitialize",   (void *)&msg_init },
        { "libSceMsgDialog", "libSceMsgDialog", "b06Hh0DPEaE", "sceMsgDialogOpen",         (void *)&msg_open },
        { "libSceMsgDialog", "libSceMsgDialog", "6fIC3XKt2k0", "sceMsgDialogUpdateStatus", (void *)&msg_update },
        { "libSceMsgDialog", "libSceMsgDialog", "ePw-kqZmelo", "sceMsgDialogTerminate",    (void *)&msg_term },
        /* libSceErrorDialog (4) */
        { "libSceErrorDialog", "libSceErrorDialog", "I88KChlynSs", "sceErrorDialogInitialize",   (void *)&err_init },
        { "libSceErrorDialog", "libSceErrorDialog", "M2ZF-ClLhgY", "sceErrorDialogOpen",         (void *)&err_open },
        { "libSceErrorDialog", "libSceErrorDialog", "WWiGuh9XfgQ", "sceErrorDialogUpdateStatus", (void *)&err_update },
        { "libSceErrorDialog", "libSceErrorDialog", "9XAxK2PMwk8", "sceErrorDialogTerminate",    (void *)&err_term },
        /* libSceImeDialog (5) */
        { "libSceImeDialog", "libSceImeDialog", "NUeBrN7hzf0", "sceImeDialogInit",      (void *)&ime_init },
        { "libSceImeDialog", "libSceImeDialog", "IADmD4tScBY", "sceImeDialogGetStatus", (void *)&ime_status },
        { "libSceImeDialog", "libSceImeDialog", "x01jxu+vxlc", "sceImeDialogGetResult", (void *)&ime_result },
        { "libSceImeDialog", "libSceImeDialog", "oBmw4xrmfKs", "sceImeDialogAbort",     (void *)&ime_abort },
        { "libSceImeDialog", "libSceImeDialog", "gyTyVn+bXMw", "sceImeDialogTerm",      (void *)&ime_term },
        /* libSceSaveDataDialog (7) */
        { "libSceSaveDataDialog", "libSceSaveDataDialog", "s9e3+YpRnzw", "sceSaveDataDialogInitialize",          (void *)&sd_dlg_init },
        { "libSceSaveDataDialog", "libSceSaveDataDialog", "4tPhsP6FpDI", "sceSaveDataDialogOpen",                (void *)&sd_dlg_open },
        { "libSceSaveDataDialog", "libSceSaveDataDialog", "KK3Bdg1RWK0", "sceSaveDataDialogUpdateStatus",        (void *)&sd_dlg_update },
        { "libSceSaveDataDialog", "libSceSaveDataDialog", "fH46Lag88XY", "sceSaveDataDialogClose",               (void *)&sd_dlg_close },
        { "libSceSaveDataDialog", "libSceSaveDataDialog", "hay1CfTmLyA", "sceSaveDataDialogProgressBarSetValue", (void *)&sd_dlg_progress },
        { "libSceSaveDataDialog", "libSceSaveDataDialog", "yEiJ-qqr6Cg", "sceSaveDataDialogGetResult",           (void *)&sd_dlg_result },
        { "libSceSaveDataDialog", "libSceSaveDataDialog", "YuH2FA7azqQ", "sceSaveDataDialogTerminate",           (void *)&sd_dlg_term },
        /* libGameCustomDataDialog (5) */
        { "libGameCustomDataDialog", "libSceGameCustomDataDialog", "xtbb-2f703A", "sceGameCustomDataDialogInitialize",   (void *)&gcd_init },
        { "libGameCustomDataDialog", "libSceGameCustomDataDialog", "5TvttyRuU84", "sceGameCustomDataDialogOpen",         (void *)&gcd_open },
        { "libGameCustomDataDialog", "libSceGameCustomDataDialog", "PkdLsRA4ON0", "sceGameCustomDataDialogUpdateStatus", (void *)&gcd_update },
        { "libGameCustomDataDialog", "libSceGameCustomDataDialog", "3vyRmRU3CL8", "sceGameCustomDataDialogClose",        (void *)&gcd_close },
        { "libGameCustomDataDialog", "libSceGameCustomDataDialog", "HwEtHFCpU5U", "sceGameCustomDataDialogTerminate",    (void *)&gcd_term },
        /* libSceUsbStorageDialog (5) */
        { "libSceUsbStorageDialog", "libSceUsbStorageDialog", "IX49aL2rOGU", "sceUsbStorageDialogInitialize",   (void *)&usbd_init },
        { "libSceUsbStorageDialog", "libSceUsbStorageDialog", "ClBMa8CWKkM", "sceUsbStorageDialogOpen",         (void *)&usbd_open },
        { "libSceUsbStorageDialog", "libSceUsbStorageDialog", "MpXK+QLRpwU", "sceUsbStorageDialogUpdateStatus", (void *)&usbd_update },
        { "libSceUsbStorageDialog", "libSceUsbStorageDialog", "ul-kdmwPExY", "sceUsbStorageDialogGetResult",    (void *)&usbd_result },
        { "libSceUsbStorageDialog", "libSceUsbStorageDialog", "O2rgVi8YyOg", "sceUsbStorageDialogTerminate",    (void *)&usbd_term },
        /* libSceUsbStorage (7) */
        { "libSceUsbStorage", "libSceUsbStorage", "BDDZwF5kuTc", "sceUsbStorageInit",             (void *)&dlg_ok },
        { "libSceUsbStorage", "libSceUsbStorage", "mryrNITeYvI", "sceUsbStorageGetDeviceList",    (void *)&usb_get_list },
        { "libSceUsbStorage", "libSceUsbStorage", "tO8DvyElInw", "sceUsbStorageIsExist",          (void *)&usb_is_exist },
        { "libSceUsbStorage", "libSceUsbStorage", "-GvBqz54ssU", "sceUsbStorageGetDeviceInfo",    (void *)&usb_no_device },
        { "libSceUsbStorage", "libSceUsbStorage", "IDYJZSeBgDs", "sceUsbStorageRequestMap",       (void *)&usb_no_device },
        { "libSceUsbStorage", "libSceUsbStorage", "fl3roYs7F9U", "sceUsbStorageRequestUnmap",     (void *)&usb_no_device },
        { "libSceUsbStorage", "libSceUsbStorage", "vFkdkzJgSpw", "sceUsbStorageRegisterCallback", (void *)&dlg_ok },
        /* libSceContentExport (5) */
        { "libSceContentExport", "libSceContentExport", "FzEWeYnAFlI", "sceContentExportInit",     (void *)&dlg_ok },
        { "libSceContentExport", "libSceContentExport", "FCygF4Ec4so", "sceContentExportStart",    (void *)&aux_unavailable },
        { "libSceContentExport", "libSceContentExport", "OWCJUmrWH1g", "sceContentExportFromFile", (void *)&aux_unavailable },
        { "libSceContentExport", "libSceContentExport", "tb3cZTCl8Ps", "sceContentExportFinish",   (void *)&dlg_ok },
        { "libSceContentExport", "libSceContentExport", "+KDWny9Y-6k", "sceContentExportTerm",     (void *)&dlg_ok },
        /* libSceVideoRecording (6) */
        { "libSceVideoRecording", "libSceVideoRecording", "s28dalBwp2g", "sceVideoRecordingOpen2",     (void *)&aux_unavailable },
        { "libSceVideoRecording", "libSceVideoRecording", "KHvkPQJDMLk", "sceVideoRecordingClose",     (void *)&aux_unavailable },
        { "libSceVideoRecording", "libSceVideoRecording", "tWoe9IlGAhs", "sceVideoRecordingStart",     (void *)&aux_unavailable },
        { "libSceVideoRecording", "libSceVideoRecording", "OOFxrMY+mfI", "sceVideoRecordingStop",      (void *)&aux_unavailable },
        { "libSceVideoRecording", "libSceVideoRecording", "Fc8qxlKINYQ", "sceVideoRecordingSetInfo",   (void *)&aux_unavailable },
        { "libSceVideoRecording", "libSceVideoRecording", "fZJQzFK4Gv4", "sceVideoRecordingGetStatus", (void *)&aux_unavailable },
        /* libSceHmd (2) */
        { "libSceHmd", "libSceHmd", "E+dPfjeQLHI", "sceHmdReprojectionSetDisplayBuffers", (void *)&aux_unavailable },
        { "libSceHmd", "libSceHmd", "NTIbBpSH9ik", "sceHmdReprojectionAddDisplayBuffer",  (void *)&aux_unavailable },
    };
    size_t count = 0;
    for (size_t i = 0; i < sizeof(defs) / sizeof(defs[0]); ++i) {
        if (nid_registry_register(reg, defs[i].mod, defs[i].lib, defs[i].nid,
                                  defs[i].name, defs[i].fn, NID_SYM_HLE)) {
            count++;
        }
    }
    return count;
}
