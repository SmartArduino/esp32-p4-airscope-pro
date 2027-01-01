#pragma once

/* Call with the LVGL lock held. */
void ui_create(void);

/* Redraws from the latest results of the analyzer and the capture. Takes the LVGL lock itself. */
void ui_refresh(void);
