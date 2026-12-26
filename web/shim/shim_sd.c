/* SPDX-License-Identifier: GPL-2.0-or-later */
/* qemu-shim: SD bus. Iteration 1: an empty slot only (no card model yet). Own code. */
#include "qemu-shim-hw.h"

int sdbus_do_command(SDBus *sd, SDRequest *req, uint8_t *response, size_t respsz)
{
    (void)sd; (void)req; (void)response; (void)respsz;
    return 0;                       /* no card: no response (time-out) */
}
void sdbus_write_byte(SDBus *sd, uint8_t value) { (void)sd; (void)value; }
uint8_t sdbus_read_byte(SDBus *sd) { (void)sd; return 0; }
void sdbus_write_data(SDBus *sd, const void *buf, size_t length) { (void)sd; (void)buf; (void)length; }
void sdbus_read_data(SDBus *sd, void *buf, size_t length) { (void)sd; memset(buf, 0, length); }
bool sdbus_data_ready(SDBus *sd) { (void)sd; return false; }
bool sdbus_get_inserted(SDBus *sd) { return sd->card != NULL; }
bool sdbus_get_readonly(SDBus *sd) { (void)sd; return false; }
