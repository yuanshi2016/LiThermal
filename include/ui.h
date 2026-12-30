#pragma once

namespace device { struct UsbStatus; }

void camera_ui_init();
void camera_usb_status(const device::UsbStatus &status);
void camera_ui_update();
void camera_reset_peak();
void camera_export_diagnostics();
void camera_notice(const char *text);
void camera_save_error(const char *text);
bool camera_recent_save_error();
bool camera_media_busy();
bool camera_usb_busy();
bool galleryCoversPreview();
void camera_take_photo_from_stream();
void camera_record_toggle_dump_stream();
