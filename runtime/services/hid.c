/*
 * hid.c - the Switch's controller service ("hid"). The game doesn't ask for button presses: it reads
 * them from a block of memory (0x40000 bytes) that this service keeps filling in. The game's commands
 * to the service only switch devices on and say which kinds of controller the game accepts.
 *
 * A thread of ours fills that memory 200 times a second with what input.c reads (keyboard, gamepad or
 * a test script). The game sees one controller: a Pro Controller as player 1, in handheld mode too.
 * Layouts: switchbrew.org/wiki/HID_services, switchbrew.org/wiki/HID_Shared_Memory
 */
#include "services.h"
#include "kernel.h"
#include "input.h"
#include "nvn/nvn.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define HID_SHARED_MEMORY_SIZE 0x40000

/* How that memory is laid out: 10 controller slots ("npads" in Switch terms) of 0x5000 bytes each,
 * starting at 0x9A00. Each slot holds the controller's kind, how its Joy-Cons are assigned, its
 * colours, and then a short history of its recent states for each kind of controller. A history is
 * a 0x20-byte header (how many entries, which one is newest) followed by 17 entries; each entry is a
 * sample number, the buttons, both sticks and a few flags. The newest entry is what the game reads. */
#define NPAD_BASE         0x9A00
#define NPAD_SIZE         0x5000
#define NPAD_LIFO_FULLKEY 0x28
#define NPAD_DEVICE_TYPE  0x4188
#define NPAD_SYSTEM_PROPS 0x4190
#define NPAD_BATTERY      0x419C
#define LIFO_ENTRIES      17
#define LIFO_ENTRY_SIZE   0x30
enum { NPAD_PLAYER1 = 0 };
enum { STYLE_FULLKEY = 1 };
enum { ATTR_CONNECTED = 1, ATTR_WIRED = 2 };

static KSharedMemory *hid_shm;
static uint32_t supported_styles;
static uint32_t joy_hold_type;
static KEvent *style_set_update_event[10];
static volatile int disconnected[10];               /* the game disconnected this controller */
static volatile int connect_request;                /* hid_connect_controllers was called */

/* A controller number to its slot in the memory: players 1-8 use slots 0-7, the handheld Joy-Cons (0x20)
 * slot 8, and "other" (0x10) slot 9 */
static int npad_index(uint32_t id) { return id < 8 ? (int)id : id == 0x20 ? 8 : id == 0x10 ? 9 : -1; }

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

/* Add one sample to a history: write the entry first, then move the "newest" index to it, so the game
 * never reads a half-written entry */
static void lifo_write(uint8_t *lifo, uint64_t sampling, const InputState *s, uint32_t attributes) {
    uint64_t index, count;
    memcpy(&index, lifo + 0x10, 8);
    memcpy(&count, lifo + 0x18, 8);
    index = (index + 1) % LIFO_ENTRIES;
    uint8_t *e = lifo + 0x20 + index * LIFO_ENTRY_SIZE;
    uint64_t buttons = s->buttons;
    /* pushing a stick past about half way also counts as a d-pad-like button press */
    if (s->lx < -16384) buttons |= 1 << 16;
    if (s->ly > 16384) buttons |= 1 << 17;
    if (s->lx > 16384) buttons |= 1 << 18;
    if (s->ly < -16384) buttons |= 1 << 19;
    if (s->rx < -16384) buttons |= 1 << 20;
    if (s->ry > 16384) buttons |= 1 << 21;
    if (s->rx > 16384) buttons |= 1 << 22;
    if (s->ry < -16384) buttons |= 1 << 23;
    put64(e, sampling);
    put64(e + 0x08, sampling);
    put64(e + 0x10, buttons);
    put32(e + 0x18, (uint32_t)s->lx); put32(e + 0x1C, (uint32_t)s->ly);
    put32(e + 0x20, (uint32_t)s->rx); put32(e + 0x24, (uint32_t)s->ry);
    put32(e + 0x28, attributes);
    put64(lifo + 0x08, LIFO_ENTRIES);
    __atomic_store_n((uint64_t *)(lifo + 0x10), index, __ATOMIC_RELEASE);
    if (count < LIFO_ENTRIES - 1) __atomic_store_n((uint64_t *)(lifo + 0x18), count + 1, __ATOMIC_RELEASE);
}

static void npad_setup(uint8_t *npad, uint32_t style, uint32_t device_type) {
    put32(npad, style);
    put32(npad + 0x04, 0);                               /* Joy-Cons assigned as a pair */
    put32(npad + 0x08, 0);                               /* the controller's colours (dark grey body, white buttons) are filled in */
    put32(npad + 0x0C, 0xFF323232); put32(npad + 0x10, 0xFFFFFFFF);
    put32(npad + 0x14, 0);
    put32(npad + 0x18, 0xFF323232); put32(npad + 0x1C, 0xFFFFFFFF);
    put32(npad + 0x20, 0xFF323232); put32(npad + 0x24, 0xFFFFFFFF);
    put32(npad + NPAD_DEVICE_TYPE, device_type);
    /* it has power and the usual buttons: A/B/X/Y, +, - and the d-pad */
    put64(npad + NPAD_SYSTEM_PROPS, 1 << 3 | 1 << 4 | 1 << 5 | 1 << 11 | 1 << 13 | 1 << 14 | 1 << 15);
    for (int i = 0; i < 3; i++) put32(npad + NPAD_BATTERY + 4 * i, 4);   /* battery full */
}

/* One controller, a Pro Controller as player 1, whether the Switch would be docked or handheld.
 * Showing the handheld Joy-Cons as well made the game see a second controller pressing buttons after
 * it had picked one: every press opened the "choose your controller" screen again and was lost. */
static void *input_thread(void *arg) {
    (void)arg;
    uint8_t *npad = hid_shm->host + NPAD_BASE + NPAD_PLAYER1 * NPAD_SIZE;
    npad_setup(npad, STYLE_FULLKEY, 1);
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    for (uint64_t sampling = 1;; sampling++) {
        InputState s = input_get();
        /* a disconnected controller comes back when one of its buttons is pressed, as on a real
         * Switch, or when the "choose your controller" screen connects it */
        int request = connect_request;
        connect_request = 0;
        if ((s.buttons || request) && disconnected[NPAD_PLAYER1]) {
            npad_setup(npad, STYLE_FULLKEY, 1);
            disconnected[NPAD_PLAYER1] = 0;
            if (style_set_update_event[NPAD_PLAYER1]) kevent_signal(style_set_update_event[NPAD_PLAYER1]);
            fprintf(stderr, "hid: controller reconnected by %s (frame %llu)\n", request ? "the controller applet" : "a button press",
                    (unsigned long long)nvn_frame_count());
        }
        if (!disconnected[NPAD_PLAYER1]) lifo_write(npad + NPAD_LIFO_FULLKEY, sampling, &s, ATTR_CONNECTED | ATTR_WIRED);
        next.tv_nsec += 5000000;                         /* 200 times a second */
        if (next.tv_nsec >= 1000000000) { next.tv_sec++; next.tv_nsec -= 1000000000; }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
    }
    return NULL;
}

void hid_connect_controllers(void) { connect_request = 1; }

static void applet_resource_dispatch(ServiceObject *self, IpcCall *call) {
    switch (call->cmd) {
    case 0:                                       /* GetSharedMemoryHandle: gives the game the input memory */
        ipc_out_handle(call, kshm_handle(hid_shm), 0);
        break;
    default:
        ipc_unknown_command(self, call);
    }
}
static const ServiceType applet_resource_type = { "hid:IAppletResource", applet_resource_dispatch, NULL };

/* ---- rumble: the game's values are passed to input.c, and main.c drives the real motors ----
 * The game names a motor with 4 bytes: controller kind, controller number, side (0 left, 1 right), unused.
 * Each value it sends is 4 floats: strength and frequency of a low tone, then of a high tone (a Pro
 * Controller has one motor per side, each able to play a low and a high tone at once).
 * switchbrew.org/wiki/HID_services#VibrationDeviceHandle */
static int trace_rumble = -1;

static void vibration_send(uint32_t handle, const float v[4]) {
    uint32_t npad = handle >> 8 & 0xff, side = handle >> 16 & 0xff;
    if (npad != 0 && npad != 0x20) return;           /* (player 1 or handheld: both mean our one controller) */
    float a = v[0] > v[2] ? v[0] : v[2];
    if (trace_rumble < 0) trace_rumble = getenv("LAA_TRACE_RUMBLE") != NULL;
    if (trace_rumble) fprintf(stderr, "hid: vibration %08x side %u: low %.2f@%.0f high %.2f@%.0f (frame %llu)\n", handle, side,
                              v[0], v[1], v[2], v[3], (unsigned long long)nvn_frame_count());
    input_set_rumble((int)side, a);
}

static void vibration_list_dispatch(ServiceObject *self, IpcCall *call) {
    switch (call->cmd) {
    case 0:                                       /* InitializeVibrationDevice: nothing to set up */
        break;
    default:
        ipc_unknown_command(self, call);
    }
}
static const ServiceType vibration_list_type = { "hid:IActiveVibrationDeviceList", vibration_list_dispatch, NULL };

static void hid_dispatch(ServiceObject *self, IpcCall *call) {
    switch (call->cmd) {
    case 0:                                       /* CreateAppletResource: the object that hands out the input memory */
        ipc_out_object(call, ipc_new_object(&applet_resource_type, NULL));
        break;
    case 1: case 11: case 21: case 31:            /* Activate DebugPad / TouchScreen / Mouse / Keyboard */
    case 40: case 41:                             /* AcquireXpad..., ActivateXpad */
    case 66: case 67:                             /* Start/StopSixAxisSensor */
    case 79: case 80:                             /* SetGyroscopeZeroDriftMode... */
    case 82:                                      /* IsSixAxisSensorAtRest: motion sensors aren't used; a fixed answer */
    case 103: case 104:                           /* ActivateNpad, DeactivateNpad */
    case 102: {                                   /* SetSupportedNpadIdType(list) */
        IpcBuffer b = ipc_in_buffer(call, 0);
        const uint32_t *ids = ipc_guest_ptr(b.addr, b.size);
        fprintf(stderr, "hid: supported npad ids:");
        for (uint64_t i = 0; ids && i < b.size / 4; i++) fprintf(stderr, " %#x", ids[i]);
        fprintf(stderr, "\n");
        break;
    }
    case 109:                                     /* ActivateNpadWithRevision */
    case 122: case 123: case 124:                 /* SetNpadJoyAssignmentMode Single/Dual */
    case 125:                                     /* MergeSingleJoyAsDualJoy */
    case 128:                                     /* SetNpadHandheldActivationMode */
    case 1000:                                    /* SetNpadCommunicationMode */
        break;
    case 100:                                     /* SetSupportedNpadStyleSet(styles) */
        supported_styles = ipc_in32(call, 0);
        fprintf(stderr, "hid: supported styles %#x\n", supported_styles);
        break;
    case 101:                                     /* GetSupportedNpadStyleSet -> styles */
        ipc_out32(call, supported_styles);
        break;
    case 106:                                     /* AcquireNpadStyleSetUpdateEventHandle: a signal for "the controller kind changed" */
    {
        /* one event per controller */
        int i = npad_index(ipc_in32(call, 0));
        if (i < 0) { ipc_out_handle(call, 0, 0); break; }
        if (!style_set_update_event[i]) {
            style_set_update_event[i] = kevent_new("hid: npad style set update");
            kevent_signal(style_set_update_event[i]);    /* our controllers are already connected */
        }
        ipc_out_handle(call, kevent_readable_handle(style_set_update_event[i]), 0);
    }
        break;
    case 107: {                                   /* DisconnectNpad(controller number) */
        int i = npad_index(ipc_in32(call, 0));
        if (i < 0 || disconnected[i]) break;
        disconnected[i] = 1;
        uint8_t *npad = hid_shm->host + NPAD_BASE + (size_t)i * NPAD_SIZE;
        if (i == NPAD_PLAYER1) {
            put32(npad, 0);                               /* no style, no device */
            put32(npad + NPAD_DEVICE_TYPE, 0);
        }
        if (style_set_update_event[i]) kevent_signal(style_set_update_event[i]);
        fprintf(stderr, "hid: the game disconnected npad %d (frame %llu)\n", i, (unsigned long long)nvn_frame_count());
        break;
    }
    case 108:                                     /* GetPlayerLedPattern: which player lights to show */
        ipc_out64(call, 1);
        break;
    case 120:                                     /* SetNpadJoyHoldType: Joy-Cons held upright or sideways */
        joy_hold_type = (uint32_t)ipc_in64(call, 8);
        break;
    case 121:                                     /* GetNpadJoyHoldType: Joy-Cons held upright or sideways */
        ipc_out64(call, joy_hold_type);
        break;
    case 200: {                                   /* GetVibrationDeviceInfo(motor): what kind of motor, and on which side */
        uint32_t side = ipc_in32(call, 0) >> 16 & 0xff;
        ipc_out32(call, 1);                           /* the kind a Pro Controller has */
        ipc_out32(call, side == 0 ? 1 : 2);           /* left, right */
        break;
    }
    case 201: {                                   /* SendVibrationValue(motor, value): one motor */
        float v[4];
        for (int i = 0; i < 4; i++) { uint32_t w = ipc_in32(call, 4 + 4 * i); memcpy(&v[i], &w, 4); }
        vibration_send(ipc_in32(call, 0), v);
        break;
    }
    case 206: {                                   /* SendVibrationValues(motors, values): several at once */
        IpcBuffer hb = ipc_in_buffer(call, 0), vb = ipc_in_buffer(call, 1);
        const uint8_t *h = ipc_guest_ptr(hb.addr, hb.size), *vp = ipc_guest_ptr(vb.addr, vb.size);
        for (uint64_t i = 0; h && vp && i < hb.size / 4 && i < vb.size / 16; i++) {
            uint32_t handle;
            float v[4];
            memcpy(&handle, h + 4 * i, 4);
            memcpy(v, vp + 16 * i, 16);
            vibration_send(handle, v);
        }
        break;
    }
    case 203:                                     /* CreateActiveVibrationDeviceList: the game's list of motors in use */
        ipc_out_object(call, ipc_new_object(&vibration_list_type, NULL));
        break;
    default:
        ipc_unknown_command(self, call);
    }
}
static const ServiceType hid_type = { "hid", hid_dispatch, NULL };

ServiceObject *service_hid_create(void) {
    if (!hid_shm) {
        hid_shm = kshm_new(HID_SHARED_MEMORY_SIZE);
        pthread_t t;
        pthread_create(&t, NULL, input_thread, NULL);
        pthread_detach(t);
    }
    return ipc_new_object(&hid_type, NULL);
}
