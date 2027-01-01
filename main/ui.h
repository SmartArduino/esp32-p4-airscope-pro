#pragma once

/* Call with the LVGL lock held. */
void ui_create(void);

/* Redraws from the latest analyzer results. Takes the LVGL lock itself. */
void ui_refresh(void);
