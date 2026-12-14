#include "app.h"
#include "dmm_serial.h"
#include "serial_protocol.h"
#include "screenshot_store.h"
#include "screenshot_viewer.h"
#include "fpga_save.h"
#include "zw_api.h"

void app_mainloop(void) {
    zw_auto_power_off_check();
    fpga_save_poll();
    screenshot_preview_poll();
    screenshot_viewer_poll();
    dmm_serial_poll();
    serial_protocol_poll();
}
