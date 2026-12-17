/**
  * @file    app_gui.h
  * @brief   LVGL GUI task (stage 4): 4 screens on ILI9341 320x240 + XPT2046
  *
  *  Page 1  Login   : password gate (123456) with on-screen keypad
  *  Page 2  Monitor : temp/hum meters + LED switch + WiFi/cloud status
  *  Page 3  Network : SSID, cloud state, manual publish button, event log
  *  Page 4  OTA     : firmware version, progress bar, check-update button
  *
  *  Data sources: app_sensor_get_latest / app_mqtt_online / app_ota_gui_status
  *  (GUI only READS small shared vars; LVGL objects are touched ONLY in guiTask)
  */
#ifndef __APP_GUI_H
#define __APP_GUI_H

#include "main.h"

/* Create guiTask. Call from app_rtos_init (before scheduler starts). */
void app_gui_init(void);

#endif /* __APP_GUI_H */
