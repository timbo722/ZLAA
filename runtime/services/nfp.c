/*
 * nfp.c - "nfp:user", the amiibo service.
 *
 * The game uses it in Dampé's shack: put an amiibo on the controller's reader (NFC) and get something for the Chamber
 * Dungeon. We have no reader. The service still has to be there: before, the app closed when the game opened that
 * menu. So we show one reader, on player 1's controller, that searches for as long as the game likes and never finds
 * a figure: to the game it looks as if nobody put one down, and the player backs out of the menu.
 *
 * switchbrew.org/wiki/NFC_services#nfp:user
 */
#include "services.h"
#include "kernel.h"
#include <stdio.h>
#include <string.h>

#define NFP_WRONG_DEVICE_STATE MAKE_RESULT(115, 73)   /* "not now": e.g. reading a figure when none was found */

enum { DEVICE_INITIALIZED = 0, DEVICE_SEARCHING = 1 };   /* (what the reader is doing; 2 and up need a figure) */
static uint32_t initialized, device_state;
static KEvent *found_event, *removed_event, *available_event;   /* (never signalled: nothing ever happens) */

static void out_event(IpcCall *call, KEvent **e, const char *name) {
    if (!*e) *e = kevent_new(name);
    ipc_out_handle(call, kevent_readable_handle(*e), 0);
}

static void user_dispatch(ServiceObject *self, IpcCall *call) {
    (void)self;
    switch (call->cmd) {
    case 0:                                          /* Initialize */
        initialized = 1;
        device_state = DEVICE_INITIALIZED;
        fprintf(stderr, "nfp: the game opened the amiibo reader (there is none: no figure will be found)\n");
        break;
    case 1:                                          /* Finalize */
        initialized = 0;
        device_state = DEVICE_INITIALIZED;
        break;
    case 2: {                                        /* ListDevices(out handles of 8 bytes each) -> i32 count */
        IpcBuffer b = ipc_out_buffer(call, 0);
        uint8_t *p = b.size >= 8 ? ipc_guest_ptr(b.addr, 8) : NULL;
        if (p) memset(p, 0, 8);                      /* (its handle starts with the controller's id: 0 = player 1) */
        ipc_out32(call, p != NULL);
        break;
    }
    case 3:                                          /* StartDetection(handle) */
        device_state = DEVICE_SEARCHING;
        break;
    case 4:                                          /* StopDetection(handle) */
        device_state = DEVICE_INITIALIZED;
        break;
    case 17:                                         /* AttachActivateEvent(handle): a figure was found */
        out_event(call, &found_event, "nfp: amiibo found");
        break;
    case 18:                                         /* AttachDeactivateEvent(handle): it was taken away */
        out_event(call, &removed_event, "nfp: amiibo removed");
        break;
    case 19:                                         /* GetState -> 0 not initialized, 1 initialized */
        ipc_out32(call, initialized);
        break;
    case 20:                                         /* GetDeviceState(handle) */
        ipc_out32(call, device_state);
        break;
    case 21:                                         /* GetNpadId(handle) -> player 1 */
        ipc_out32(call, 0);
        break;
    case 23:                                         /* AttachAvailabilityChangeEvent */
        out_event(call, &available_event, "nfp: reader available");
        break;
    default:                                         /* the rest reads or writes the figure on the reader */
        fprintf(stderr, "nfp: command %u without an amiibo: refused\n", call->cmd);
        call->result = NFP_WRONG_DEVICE_STATE;
    }
}
static const ServiceType user_type = { "nfp:IUser", user_dispatch, NULL };

static void nfp_dispatch(ServiceObject *self, IpcCall *call) {
    if (call->cmd == 0) ipc_out_object(call, ipc_new_object(&user_type, NULL));   /* CreateUserInterface */
    else ipc_unknown_command(self, call);
}
static const ServiceType nfp_type = { "nfp:user", nfp_dispatch, NULL };

ServiceObject *service_nfp_create(void) { return ipc_new_object(&nfp_type, NULL); }
