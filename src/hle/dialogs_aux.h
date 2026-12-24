#ifndef MLB17_HLE_DIALOGS_AUX_H
#define MLB17_HLE_DIALOGS_AUX_H

#include "loader/nid.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum OrbisCommonDialogStatus {
    ORBIS_DIALOG_STATUS_NONE        = 0,
    ORBIS_DIALOG_STATUS_INITIALIZED = 1,
    ORBIS_DIALOG_STATUS_RUNNING     = 2,
    ORBIS_DIALOG_STATUS_FINISHED    = 3
} OrbisCommonDialogStatus;

typedef enum OrbisCommonDialogResult {
    ORBIS_DIALOG_RESULT_OK            = 0,
    ORBIS_DIALOG_RESULT_USER_CANCELED = 1
} OrbisCommonDialogResult;

/* Registers 51 symbols across:
 *   libSceCommonDialog (1), libSceMsgDialog (4), libSceErrorDialog (4),
 *   libSceImeDialog (5), libSceSaveDataDialog (7), libGameCustomDataDialog (5),
 *   libSceUsbStorageDialog (5), libSceUsbStorage (7), libSceContentExport (5),
 *   libSceVideoRecording (6), libSceHmd (2). */
size_t hle_register_dialogs_aux_symbols(NidRegistry *reg);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_HLE_DIALOGS_AUX_H */
