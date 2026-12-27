#pragma once

void camera_ui_init();
void camera_ui_update();
void camera_reset_peak();
void camera_notice(const char *text);
bool camera_media_busy();
bool galleryCoversPreview();
void camera_take_photo_from_stream();
void camera_record_toggle_dump_stream();
