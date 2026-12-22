/*
 * services.h - the Switch system services the game talks to (one file each in this folder).
 * Each service is a ServiceType with a function that answers commands: a switch on call->cmd that
 * reads the arguments and writes the reply. Command lists: switchbrew.org/wiki/Services_API.
 */
#ifndef SERVICES_H
#define SERVICES_H

#include "ipc.h"

/* The one user profile we pretend exists (a Switch user id is 16 bytes, never all zero) */
#define LAA_USER_ID_LO 0x0000000000000001ull
#define LAA_USER_ID_HI 0x4C41415245434F4Dull     /* "MOCERAAL": just recognisable */

ServiceObject *service_sm_create(void);
ServiceObject *service_lm_create(void);
ServiceObject *service_applet_oe_create(void);
ServiceObject *service_apm_create(void);
ServiceObject *service_pctl_create(void);
ServiceObject *service_aoc_create(void);
ServiceObject *service_mm_create(void);
ServiceObject *service_prepo_create(void);
ServiceObject *service_nfp_create(void);           /* nfp.c: amiibo */
ServiceObject *service_nvdrv_create(void);
ServiceObject *service_time_create(void);
ServiceObject *service_fsp_create(void);
ServiceObject *service_acc_create(void);
ServiceObject *service_set_create(void);
ServiceObject *service_set_sys_create(void);
ServiceObject *service_hid_create(void);
ServiceObject *service_vi_create(void);
/* how many screen refreshes (vsyncs) have been signalled; waiting (at most 100 ms) until that many have been */
uint64_t vi_vsync_count(void);
void vi_wait_vsync_count(uint64_t target);
void vi_wait_vsync_counted(void);             /* the game has counted the last one */
ServiceObject *service_pl_create(void);
ServiceObject *service_audren_create(void);
ServiceObject *service_audout_create(void);

/* Look up a service by the name the game asks for ("fsp-srv", "hid", ...). Services we
 * haven't written yet still open, and stop the program on their first command. */
ServiceObject *service_open(const char *name);

const char *set_language_name(void); /* set.c: the console's language code ("en-US", LAA_LANGUAGE) */
int applet_handheld(void);          /* applet.c: are we a handheld (1280x720) Switch? */
void hid_connect_controllers(void); /* hid.c: (re)connect player 1 / handheld, as the Switch's "choose your controller" screen does */

#endif
