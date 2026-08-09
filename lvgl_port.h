#ifndef LVGL_PORT_H
#define LVGL_PORT_H

#include <lvgl.h>
#include "board_power_bsp.h"
#include "epaper_driver_bsp.h"

#ifdef __cplusplus
extern "C" {
#endif

void lvgl_port_init(void);
void lvgl_port_deinit(void);
void lvgl_port_force_full_refresh(void);
board_power_bsp_t* get_power_handle(void);
epaper_driver_display* get_driver_handle(void);

#ifdef __cplusplus
}
#endif

#endif