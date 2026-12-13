#pragma once
#include "esp_err.h"
typedef void *usb_phy_handle_t;
typedef enum { USB_PHY_CTRL_OTG, USB_PHY_CTRL_SERIAL_JTAG } usb_phy_controller_t;
typedef enum { USB_PHY_TARGET_INT } usb_phy_target_t;
typedef enum { USB_OTG_MODE_DEVICE } usb_otg_mode_t;
typedef enum { USB_PHY_SPEED_FULL } usb_phy_speed_t;
typedef struct {
    usb_phy_controller_t controller;
    usb_phy_target_t target;
    usb_otg_mode_t otg_mode;
    usb_phy_speed_t otg_speed;
} usb_phy_config_t;
esp_err_t usb_new_phy(const usb_phy_config_t *config, usb_phy_handle_t *phy);
esp_err_t usb_del_phy(usb_phy_handle_t phy);
