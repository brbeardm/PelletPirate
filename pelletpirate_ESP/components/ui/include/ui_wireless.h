#ifndef UI_WIRELESS_H
#define UI_WIRELESS_H

#include "lvgl.h"

// Settings > WIRELESS PROBES — LCD admission screen (spec §3):
// active probes (click = forget) + detected probes (click = activate).
lv_obj_t *ui_wireless_create(void);

#endif
