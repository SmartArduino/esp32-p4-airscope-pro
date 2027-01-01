/* Touch UI: busy time of all channels, the devices using one of them, and recording its frames. */
#include "ui.h"

#include <stdio.h>

#include "esp_lvgl_port.h"
#include "esp_mac.h"
#include "lvgl.h"

#include "analyzer.h"
#include "capture.h"

#define COL_BG     0x0b1220
#define COL_PANEL  0x131c2e
#define COL_LINE   0x26324a
#define COL_TEXT   0xe5e9f0
#define COL_DIM    0x8793a8
#define COL_ACCENT 0x38bdf8
#define COL_QUIET  0x22c55e
#define COL_MEDIUM 0xf59e0b
#define COL_BUSY   0xef4444

#define MARGIN     10
#define CONTENT_W  460

typedef struct {
    const char *title;
    uint16_t freq_min;
    uint16_t freq_max;
    int label_step; /* draw every n-th channel number */
    lv_obj_t *panel;
} band_t;

static band_t s_bands[] = {
    { "2.4 GHz", 2400, 2500, 1, NULL },
    { "5 GHz", 5000, 5900, 2, NULL },
};
#define BAND_COUNT (sizeof(s_bands) / sizeof(s_bands[0]))

static analyzer_state_t s_snap;
static int s_selected = -1; /* index into s_snap.channels */
static lv_font_t s_name_font; /* network names may contain Chinese */

static lv_obj_t *s_sweeps;
static lv_obj_t *s_summary;
static lv_obj_t *s_sel_title;
static lv_obj_t *s_sel_info;
static lv_obj_t *s_controls;

static lv_obj_t *s_detail;
static lv_obj_t *s_detail_title;
static lv_obj_t *s_tile_busy;
static lv_obj_t *s_tile_decoded;
static lv_obj_t *s_tile_frames;
static lv_obj_t *s_history;
static lv_obj_t *s_detail_note;
static lv_obj_t *s_table;

static lv_obj_t *s_capture;
static lv_obj_t *s_capture_title;
static lv_obj_t *s_capture_back;
static lv_obj_t *s_capture_filter[2]; /* all frames, management only */
static lv_obj_t *s_capture_time;
static lv_obj_t *s_capture_size;
static lv_obj_t *s_capture_frames;
static lv_obj_t *s_capture_lost;
static lv_obj_t *s_capture_types;
static lv_obj_t *s_capture_status;
static lv_obj_t *s_capture_button;
static bool s_management_only;

/* ---- Helpers ---- */

static uint32_t busy_color(int percent)
{
    return percent < 25 ? COL_QUIET : percent < 50 ? COL_MEDIUM : COL_BUSY;
}

static void draw_text(lv_layer_t *layer, const char *text, const lv_font_t *font, uint32_t color,
                      int x1, int y1, int x2, lv_text_align_t align)
{
    lv_draw_label_dsc_t dsc;
    lv_draw_label_dsc_init(&dsc);
    dsc.text = text;
    dsc.text_local = 1;
    dsc.font = font;
    dsc.color = lv_color_hex(color);
    dsc.align = align;
    lv_area_t area = { x1, y1, x2, y1 + lv_font_get_line_height(font) };
    lv_draw_label(layer, &dsc, &area);
}

static void draw_hline(lv_layer_t *layer, int x1, int x2, int y, uint32_t color, int width)
{
    lv_draw_line_dsc_t line;
    lv_draw_line_dsc_init(&line);
    line.color = lv_color_hex(color);
    line.width = width;
    line.p1.x = x1;
    line.p1.y = y;
    line.p2.x = x2;
    line.p2.y = y;
    lv_draw_line(layer, &line);
}

static void draw_bar(lv_layer_t *layer, int x1, int y1, int x2, int y2, uint32_t color, int radius)
{
    lv_draw_rect_dsc_t rect;
    lv_draw_rect_dsc_init(&rect);
    rect.bg_color = lv_color_hex(color);
    rect.radius = radius;
    lv_area_t area = { x1, y1, x2, y2 };
    lv_draw_rect(layer, &rect, &area);
}

static lv_obj_t *make_label(lv_obj_t *parent, const lv_font_t *font, uint32_t color, const char *text)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    return label;
}

static lv_obj_t *make_panel(lv_obj_t *parent, int x, int y, int w, int h)
{
    lv_obj_t *panel = lv_obj_create(parent);
    lv_obj_set_pos(panel, x, y);
    lv_obj_set_size(panel, w, h);
    lv_obj_set_style_bg_color(panel, lv_color_hex(COL_PANEL), 0);
    lv_obj_set_style_border_width(panel, 0, 0);
    lv_obj_set_style_radius(panel, 12, 0);
    lv_obj_set_style_pad_all(panel, 0, 0);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    return panel;
}

static lv_obj_t *make_button(lv_obj_t *parent, int x, int y, int w, int h, const char *text, uint32_t color,
                             lv_event_cb_t cb, void *arg)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_bg_color(btn, lv_color_hex(color), 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_radius(btn, 8, 0);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, arg);
    lv_obj_center(make_label(btn, &lv_font_montserrat_16, color == COL_ACCENT ? COL_BG : COL_TEXT, text));
    return btn;
}

/* ---- Channel overview ---- */

/* First channel of the band and how many follow */
static int band_range(const band_t *band, int *first)
{
    int count = 0;
    *first = 0;
    for (int i = 0; i < (int)s_snap.channel_count; i++) {
        if (s_snap.channels[i].freq >= band->freq_min && s_snap.channels[i].freq <= band->freq_max) {
            if (count++ == 0) {
                *first = i;
            }
        }
    }
    return count;
}

static void band_plot(const lv_area_t *a, int count, int *left, int *slot)
{
    *left = a->x1 + 44;
    *slot = count ? (a->x2 - 8 - *left) / count : 0;
}

/* Bar: average busy time. Thin mark above it: highest recent value. */
static void band_draw(lv_event_t *e)
{
    const band_t *band = lv_event_get_user_data(e);
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t a;
    lv_obj_get_coords(lv_event_get_target(e), &a);

    int first, left, slot, networks = 0;
    int count = band_range(band, &first);
    band_plot(&a, count, &left, &slot);
    for (int i = 0; i < count; i++) {
        networks += s_snap.channels[first + i].networks;
    }

    char buf[32];
    draw_text(layer, band->title, &lv_font_montserrat_20, COL_TEXT, a.x1 + 14, a.y1 + 10, a.x2, LV_TEXT_ALIGN_LEFT);
    snprintf(buf, sizeof(buf), "%d networks", networks);
    draw_text(layer, buf, &lv_font_montserrat_14, COL_DIM, a.x1, a.y1 + 14, a.x2 - 14, LV_TEXT_ALIGN_RIGHT);

    int top = a.y1 + 54;
    int bottom = a.y2 - 28;
    int height = bottom - top;
    for (int level = 25; level <= 100; level += 25) {
        int y = bottom - level * height / 100;
        draw_hline(layer, left, a.x2 - 8, y, COL_LINE, 1);
        snprintf(buf, sizeof(buf), "%d%%", level);
        draw_text(layer, buf, &lv_font_montserrat_12, COL_DIM, a.x1 + 2, y - 7, left - 6, LV_TEXT_ALIGN_RIGHT);
    }

    for (int i = 0; i < count; i++) {
        const channel_info_t *ch = &s_snap.channels[first + i];
        bool selected = first + i == s_selected;
        int x = left + i * slot;
        int x1 = x + 2;
        int x2 = x + slot - 3;

        if (selected) {
            draw_bar(layer, x, top - 18, x + slot - 1, a.y2 - 6, COL_LINE, 4);
        }
        if (ch->measured) {
            int h = ch->busy * height / 100;
            int peak_y = bottom - ch->peak * height / 100;
            draw_bar(layer, x1, bottom - (h < 3 ? 3 : h), x2, bottom, busy_color(ch->busy), 2);
            draw_bar(layer, x1, peak_y - 1, x2, peak_y, COL_TEXT, 0);
            if (slot >= 24 || selected) {
                snprintf(buf, sizeof(buf), "%d", ch->busy);
                draw_text(layer, buf, &lv_font_montserrat_12, COL_TEXT, x - 8, peak_y - 17, x + slot + 7,
                          LV_TEXT_ALIGN_CENTER);
            }
        } else {
            draw_bar(layer, x1, bottom - 2, x2, bottom, COL_LINE, 2);
        }
        if (i % band->label_step == 0) {
            snprintf(buf, sizeof(buf), "%d", ch->number);
            draw_text(layer, buf, &lv_font_montserrat_12, selected ? COL_TEXT : COL_DIM, x - 8, bottom + 7,
                      x + slot + 7, LV_TEXT_ALIGN_CENTER);
        }
    }
}

static void show_selection(void)
{
    if (s_selected < 0 || s_selected >= (int)s_snap.channel_count) {
        return;
    }
    const channel_info_t *ch = &s_snap.channels[s_selected];
    lv_obj_remove_flag(s_controls, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text_fmt(s_sel_title, "Channel %d    %d MHz", ch->number, ch->freq);
    if (!ch->measured) {
        lv_label_set_text(s_sel_info, "Not measured yet");
    } else if (ch->noise_dbm) {
        lv_label_set_text_fmt(s_sel_info, "Busy %d%%    Peak %d%%    Noise %d dBm    %d networks", ch->busy, ch->peak,
                              ch->noise_dbm, ch->networks);
    } else {
        lv_label_set_text_fmt(s_sel_info, "Busy %d%%    Peak %d%%    %d networks", ch->busy, ch->peak, ch->networks);
    }
}

static void select_channel(int index)
{
    if (index < 0 || index >= (int)s_snap.channel_count) {
        return;
    }
    s_selected = index;
    show_selection();
    for (size_t i = 0; i < BAND_COUNT; i++) {
        lv_obj_invalidate(s_bands[i].panel);
    }
}

static void band_clicked(lv_event_t *e)
{
    const band_t *band = lv_event_get_user_data(e);
    lv_area_t a;
    lv_point_t p;
    int first, left, slot;

    lv_obj_get_coords(lv_event_get_target(e), &a);
    lv_indev_get_point(lv_indev_active(), &p);
    int count = band_range(band, &first);
    band_plot(&a, count, &left, &slot);
    if (count) {
        int i = p.x < left ? 0 : (p.x - left) / slot;
        select_channel(first + (i < count ? i : count - 1));
    }
}

static void step_clicked(lv_event_t *e)
{
    select_channel(s_selected + (int)(intptr_t)lv_event_get_user_data(e));
}

/* Only the 2.4 GHz channels that do not overlap each other, and the 5 GHz ones that allow 80 MHz and
 * have no radar rules */
static bool suggestable(const channel_info_t *ch)
{
    if (ch->freq < 5000) {
        return ch->number == 1 || ch->number == 6 || ch->number == 11;
    }
    return ch->number <= 48 || (ch->number >= 149 && ch->number <= 161);
}

static void show_summary(void)
{
    const channel_info_t *best[BAND_COUNT] = { NULL };

    if (s_snap.status == ANALYZER_FAILED) {
        lv_label_set_text(s_summary, "Wireless module did not start. See the serial log.");
        return;
    }
    if (s_snap.status == ANALYZER_STARTING) {
        return;
    }
    if (s_snap.sweeps == 0) {
        lv_label_set_text(s_summary, "Measuring all channels...");
        return;
    }
    for (size_t i = 0; i < s_snap.channel_count; i++) {
        const channel_info_t *ch = &s_snap.channels[i];
        const channel_info_t **b = &best[ch->freq < 5000 ? 0 : 1];
        if (ch->measured && suggestable(ch) && (!*b || ch->busy < (*b)->busy)) {
            *b = ch;
        }
    }
    char text[2][24] = { "none", "none" };
    for (size_t i = 0; i < BAND_COUNT; i++) {
        if (best[i]) {
            snprintf(text[i], sizeof(text[i]), "ch %d (%d%%)", best[i]->number, best[i]->busy);
        }
    }
    lv_label_set_text_fmt(s_summary, "Suggested:   2.4 GHz %s    5 GHz %s", text[0], text[1]);
}

/* ---- Devices on one channel ---- */

static void history_draw(lv_event_t *e)
{
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t a;
    lv_obj_get_coords(lv_event_get_target(e), &a);

    int left = a.x1 + 44;
    int right = a.x2 - 10;
    int top = a.y1 + 40;
    int bottom = a.y2 - 12;
    int height = bottom - top;
    char buf[16];

    draw_text(layer, "Decoded air time, last minute", &lv_font_montserrat_14, COL_DIM, a.x1 + 14, a.y1 + 10, a.x2,
              LV_TEXT_ALIGN_LEFT);
    for (int level = 0; level <= 100; level += 50) {
        int y = bottom - level * height / 100;
        draw_hline(layer, left, right, y, COL_LINE, 1);
        snprintf(buf, sizeof(buf), "%d%%", level);
        draw_text(layer, buf, &lv_font_montserrat_12, COL_DIM, a.x1 + 2, y - 7, left - 6, LV_TEXT_ALIGN_RIGHT);
    }
    int step = (right - left) / HISTORY_SECONDS;
    for (int i = 0; i < HISTORY_SECONDS; i++) {
        int h = s_snap.history[i] * height / 100;
        if (h > 0) {
            draw_bar(layer, left + i * step, bottom - h, left + i * step + step - 2, bottom, COL_ACCENT, 1);
        }
    }
    if (s_selected >= 0 && s_snap.channels[s_selected].measured) {
        int busy = s_snap.channels[s_selected].busy;
        draw_hline(layer, left, right, bottom - busy * height / 100, busy_color(busy), 2);
    }
}

static lv_obj_t *make_page(lv_obj_t *scr)
{
    lv_obj_t *page = lv_obj_create(scr);
    lv_obj_set_size(page, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(page, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_border_width(page, 0, 0);
    lv_obj_set_style_radius(page, 0, 0);
    lv_obj_set_style_pad_all(page, 0, 0);
    lv_obj_remove_flag(page, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(page, LV_OBJ_FLAG_HIDDEN);
    return page;
}

static lv_obj_t *make_tile(lv_obj_t *parent, int x, int y, int w, const char *title)
{
    lv_obj_t *panel = make_panel(parent, x, y, w, 84);
    lv_obj_set_pos(make_label(panel, &lv_font_montserrat_14, COL_DIM, title), 14, 10);
    lv_obj_t *value = make_label(panel, &lv_font_montserrat_28, COL_TEXT, "-");
    lv_obj_set_pos(value, 14, 36);
    return value;
}

static void show_detail(void)
{
    const channel_info_t *ch = &s_snap.channels[s_selected];
    int decoded = (s_snap.decoded + 5) / 10;

    lv_label_set_text_fmt(s_detail_title, "Channel %d", ch->number);
    lv_label_set_text_fmt(s_tile_busy, "%d%%", ch->busy);
    lv_obj_set_style_text_color(s_tile_busy, lv_color_hex(busy_color(ch->busy)), 0);
    lv_label_set_text_fmt(s_tile_decoded, "%d%%", decoded);
    lv_label_set_text_fmt(s_tile_frames, "%d", (int)s_snap.frames);

    if (ch->measured && ch->busy > decoded + 5) {
        lv_label_set_text_fmt(s_detail_note,
                              "%d%% of the time is taken by signals that cannot be decoded: 40-160 MHz "
                              "transmissions, distant networks or interference.",
                              ch->busy - decoded);
    } else {
        lv_label_set_text(s_detail_note, "Line: total busy time. Bars: time of the frames decoded here.");
    }

    lv_table_set_row_count(s_table, s_snap.device_count + 1);
    for (size_t i = 0; i < s_snap.device_count; i++) {
        const device_info_t *d = &s_snap.devices[i];
        int row = i + 1;
        if (d->anonymous) {
            lv_table_set_cell_value(s_table, row, 0, "(all)");
            lv_table_set_cell_value(s_table, row, 1, "ACK and CTS");
        } else {
            lv_table_set_cell_value(s_table, row, 0, d->ssid[0] ? d->ssid : "(unknown)");
            lv_table_set_cell_value_fmt(s_table, row, 1, MACSTR, MAC2STR(d->mac));
        }
        lv_table_set_cell_value(s_table, row, 2, d->anonymous ? "" : d->is_ap ? "AP" : "Client");
        lv_table_set_cell_value_fmt(s_table, row, 3, "%d.%d%%", d->air / 10, d->air % 10);
        lv_table_set_cell_value_fmt(s_table, row, 4, "%d", d->rssi);
        if (d->wifi_gen && !d->anonymous) {
            lv_table_set_cell_value_fmt(s_table, row, 5, "%d", d->wifi_gen);
        } else {
            lv_table_set_cell_value(s_table, row, 5, "");
        }
        for (int col = 0; col < 6; col++) {
            lv_table_add_cell_ctrl(s_table, row, col, LV_TABLE_CELL_CTRL_TEXT_CROP);
        }
    }
    lv_obj_invalidate(s_history);
}

static void open_clicked(lv_event_t *e)
{
    if (s_selected < 0 || s_selected >= (int)s_snap.channel_count) {
        return;
    }
    s_snap.device_count = 0;
    s_snap.decoded = 0;
    s_snap.frames = 0;
    lv_memzero(s_snap.history, sizeof(s_snap.history));
    show_detail();
    lv_label_set_text(s_detail_note, "Listening...");
    lv_obj_remove_flag(s_detail, LV_OBJ_FLAG_HIDDEN);
    analyzer_listen(s_snap.channels[s_selected].freq);
}

static void back_clicked(lv_event_t *e)
{
    lv_obj_add_flag(s_detail, LV_OBJ_FLAG_HIDDEN);
    analyzer_listen(0);
}

static void create_detail(lv_obj_t *scr)
{
    s_detail = make_page(scr);
    make_button(s_detail, MARGIN, 12, 56, 48, LV_SYMBOL_LEFT, COL_LINE, back_clicked, NULL);
    s_detail_title = make_label(s_detail, &lv_font_montserrat_28, COL_ACCENT, "");
    lv_obj_set_pos(s_detail_title, 82, 19);

    s_tile_busy = make_tile(s_detail, MARGIN, 76, 146, "Busy");
    s_tile_decoded = make_tile(s_detail, MARGIN + 157, 76, 146, "Decoded");
    s_tile_frames = make_tile(s_detail, MARGIN + 314, 76, 146, "Frames/s");

    s_history = make_panel(s_detail, MARGIN, 170, CONTENT_W, 170);
    lv_obj_add_event_cb(s_history, history_draw, LV_EVENT_DRAW_POST, NULL);

    s_detail_note = make_label(s_detail, &lv_font_montserrat_14, COL_DIM, "");
    lv_obj_set_pos(s_detail_note, MARGIN + 4, 350);
    lv_obj_set_width(s_detail_note, CONTENT_W - 8);

    static const int widths[] = { 128, 140, 54, 56, 44, 38 };
    static const char *heads[] = { "Network", "Device", "Type", "Air", "dBm", "Gen" };
    lv_obj_t *t = lv_table_create(s_detail);
    s_table = t;
    lv_obj_set_pos(t, MARGIN, 394);
    lv_obj_set_size(t, CONTENT_W, 450);
    lv_table_set_column_count(t, 6);
    for (int i = 0; i < 6; i++) {
        lv_table_set_column_width(t, i, widths[i]);
        lv_table_set_cell_value(t, 0, i, heads[i]);
    }
    lv_obj_set_style_bg_opa(t, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(t, 0, 0);
    lv_obj_set_style_pad_all(t, 0, 0);
    lv_obj_set_style_bg_color(t, lv_color_hex(COL_BG), LV_PART_ITEMS);
    lv_obj_set_style_text_color(t, lv_color_hex(COL_TEXT), LV_PART_ITEMS);
    lv_obj_set_style_text_font(t, &s_name_font, LV_PART_ITEMS);
    lv_obj_set_style_border_color(t, lv_color_hex(COL_LINE), LV_PART_ITEMS);
    lv_obj_set_style_border_side(t, LV_BORDER_SIDE_BOTTOM, LV_PART_ITEMS);
    lv_obj_set_style_pad_ver(t, 8, LV_PART_ITEMS);
    lv_obj_set_style_pad_hor(t, 4, LV_PART_ITEMS);
}

/* ---- Recording ---- */

static void show_filter(void)
{
    for (int i = 0; i < 2; i++) {
        bool on = s_management_only == i;
        lv_obj_set_style_bg_color(s_capture_filter[i], lv_color_hex(on ? COL_ACCENT : COL_LINE), 0);
        lv_obj_set_style_text_color(lv_obj_get_child(s_capture_filter[i], 0), lv_color_hex(on ? COL_BG : COL_TEXT), 0);
    }
}

static void set_enabled(lv_obj_t *btn, bool enabled)
{
    /* Not LV_STATE_DISABLED: the theme then makes the text unreadable */
    if (enabled) {
        lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    } else {
        lv_obj_remove_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    }
    lv_obj_set_style_opa(btn, enabled ? LV_OPA_COVER : LV_OPA_60, 0);
}

static void show_capture_status(const capture_state_t *c)
{
    static const char *const phases[] = {
        [CAPTURE_STARTING] = "Opening the TF card...",
        [CAPTURE_STOPPING] = "Saving...",
    };
    static const char *const problems[] = {
        [CAPTURE_NO_CARD] = "No TF card. Insert one and press Start again.",
        [CAPTURE_CARD_UNREADABLE] = "The TF card cannot be read. It must be formatted with FAT32. Cards above 32 GB are "
                                    "sold with exFAT, which does not work here.",
        [CAPTURE_CARD_FULL] = "The TF card is full.",
        [CAPTURE_WRITE_FAILED] = "Writing to the TF card failed.",
        [CAPTURE_RADIO_FAILED] = "The wireless module did not start listening. See the serial log.",
        [CAPTURE_NO_MEMORY] = "Not enough memory.",
    };
    char saved[96] = "";

    if (c->phase == CAPTURE_RUNNING) {
        lv_label_set_text_fmt(s_capture_status, "Recording to %s\n%d MB free on the card", c->file, (int)c->free_mb);
        return;
    }
    if (c->phase != CAPTURE_IDLE) {
        lv_label_set_text(s_capture_status, phases[c->phase]);
        return;
    }
    if (c->files && c->result == CAPTURE_WRITE_FAILED) {
        snprintf(saved, sizeof(saved), "%s is incomplete.", c->file);
    } else if (c->files > 1) {
        snprintf(saved, sizeof(saved), "Saved in %d files, the last one is %s", (int)c->files, c->file);
    } else if (c->files == 1) {
        snprintf(saved, sizeof(saved), "Saved as %s", c->file);
    }
    if (c->result != CAPTURE_OK) {
        lv_label_set_text_fmt(s_capture_status, "%s%s%s", problems[c->result], saved[0] ? "\n" : "", saved);
    } else if (saved[0]) {
        lv_label_set_text_fmt(s_capture_status, "%s\nThe card can be removed now.", saved);
    } else {
        lv_label_set_text(s_capture_status, "Insert a TF card formatted with FAT32, then press Start.");
    }
}

static void show_capture(void)
{
    capture_state_t c;
    capture_snapshot(&c);
    bool idle = c.phase == CAPTURE_IDLE;

    lv_label_set_text_fmt(s_capture_time, "%d:%02d:%02d", (int)(c.seconds / 3600), (int)(c.seconds / 60 % 60),
                          (int)(c.seconds % 60));
    if (c.bytes < 1024 * 1024) {
        lv_label_set_text_fmt(s_capture_size, "%d KB", (int)(c.bytes / 1024));
    } else {
        int tenths = c.bytes * 10 / (1024 * 1024);
        lv_label_set_text_fmt(s_capture_size, "%d.%d MB", tenths / 10, tenths % 10);
    }
    lv_label_set_text_fmt(s_capture_frames, "%u", (unsigned)c.frames);
    lv_label_set_text_fmt(s_capture_lost, "%u", (unsigned)c.lost);
    lv_obj_set_style_text_color(s_capture_lost, lv_color_hex(c.lost ? COL_BUSY : COL_TEXT), 0);
    lv_label_set_text_fmt(s_capture_types, "Management %u    Control %u    Data %u", (unsigned)c.management,
                          (unsigned)c.control, (unsigned)c.data);
    show_capture_status(&c);

    set_enabled(s_capture_back, idle);
    set_enabled(s_capture_filter[0], idle);
    set_enabled(s_capture_filter[1], idle);
    set_enabled(s_capture_button, idle || c.phase == CAPTURE_RUNNING);
    lv_label_set_text(lv_obj_get_child(s_capture_button, 0), idle ? "Start" : "Stop");
    lv_obj_set_style_bg_color(s_capture_button, lv_color_hex(idle ? COL_ACCENT : COL_BUSY), 0);
}

static void capture_open_clicked(lv_event_t *e)
{
    if (s_selected < 0 || s_selected >= (int)s_snap.channel_count) {
        return;
    }
    const channel_info_t *ch = &s_snap.channels[s_selected];
    lv_label_set_text_fmt(s_capture_title, "Record channel %d", ch->number);
    show_filter();
    show_capture();
    lv_obj_remove_flag(s_capture, LV_OBJ_FLAG_HIDDEN);
}

static void capture_back_clicked(lv_event_t *e)
{
    lv_obj_add_flag(s_capture, LV_OBJ_FLAG_HIDDEN);
}

static void capture_filter_clicked(lv_event_t *e)
{
    s_management_only = (intptr_t)lv_event_get_user_data(e);
    show_filter();
}

static void capture_button_clicked(lv_event_t *e)
{
    capture_state_t c;
    capture_snapshot(&c);
    if (c.phase == CAPTURE_IDLE) {
        const channel_info_t *ch = &s_snap.channels[s_selected];
        capture_start(ch->freq, ch->number, s_management_only);
    } else {
        capture_stop();
    }
    show_capture();
}

static void create_capture(lv_obj_t *scr)
{
    s_capture = make_page(scr);
    s_capture_back = make_button(s_capture, MARGIN, 12, 56, 48, LV_SYMBOL_LEFT, COL_LINE, capture_back_clicked, NULL);
    s_capture_title = make_label(s_capture, &lv_font_montserrat_28, COL_ACCENT, "");
    lv_obj_set_pos(s_capture_title, 82, 19);

    s_capture_filter[0] =
        make_button(s_capture, MARGIN, 76, 225, 56, "All frames", COL_LINE, capture_filter_clicked, (void *)0);
    s_capture_filter[1] = make_button(s_capture, MARGIN + 235, 76, 225, 56, "Management only", COL_LINE,
                                      capture_filter_clicked, (void *)1);

    s_capture_time = make_tile(s_capture, MARGIN, 146, 225, "Time");
    s_capture_size = make_tile(s_capture, MARGIN + 235, 146, 225, "File size");
    s_capture_frames = make_tile(s_capture, MARGIN, 240, 225, "Frames");
    s_capture_lost = make_tile(s_capture, MARGIN + 235, 240, 225, "Lost, card too slow");
    s_capture_types = make_label(s_capture, &lv_font_montserrat_14, COL_DIM, "");
    lv_obj_set_pos(s_capture_types, MARGIN + 4, 338);

    lv_obj_t *panel = make_panel(s_capture, MARGIN, 372, CONTENT_W, 110);
    s_capture_status = make_label(panel, &lv_font_montserrat_16, COL_TEXT, "");
    lv_obj_set_pos(s_capture_status, 14, 14);
    lv_obj_set_width(s_capture_status, CONTENT_W - 28);

    s_capture_button =
        make_button(s_capture, MARGIN, 496, CONTENT_W, 80, "Start", COL_ACCENT, capture_button_clicked, NULL);
    lv_obj_set_style_text_font(lv_obj_get_child(s_capture_button, 0), &lv_font_montserrat_28, 0);

    lv_obj_t *note = make_label(s_capture, &lv_font_montserrat_14, COL_DIM,
                                "Open the file with Wireshark.\n\n"
                                "The radio decodes transmissions that are 20 MHz wide. On 5 GHz most data is sent with 80 MHz "
                                "and will be missing; management and most control frames are 20 MHz wide.\n\n"
                                "Data of protected networks stays encrypted.");
    lv_obj_set_pos(note, MARGIN + 4, 596);
    lv_obj_set_width(note, CONTENT_W - 8);
}

/* ---- Entry points ---- */

void ui_create(void)
{
    s_name_font = lv_font_montserrat_14;
    s_name_font.fallback = &lv_font_simsun_16_cjk;

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(COL_BG), 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_set_pos(make_label(scr, &lv_font_montserrat_28, COL_ACCENT, "AirScope Pro"), 16, 12);
    s_sweeps = make_label(scr, &lv_font_montserrat_14, COL_DIM, "ESPP4-A");
    lv_obj_align(s_sweeps, LV_ALIGN_TOP_RIGHT, -16, 22);
    s_summary = make_label(scr, &lv_font_montserrat_16, COL_TEXT, "Starting the radio...");
    lv_obj_set_pos(s_summary, 16, 52);

    for (size_t i = 0; i < BAND_COUNT; i++) {
        lv_obj_t *panel = make_panel(scr, MARGIN, 84 + i * 300, CONTENT_W, 290);
        s_bands[i].panel = panel;
        lv_obj_add_event_cb(panel, band_draw, LV_EVENT_DRAW_POST, &s_bands[i]);
        lv_obj_add_event_cb(panel, band_clicked, LV_EVENT_CLICKED, &s_bands[i]);
    }

    lv_obj_t *info = make_panel(scr, MARGIN, 684, CONTENT_W, 160);
    s_sel_title = make_label(info, &lv_font_montserrat_20, COL_TEXT, "Busy air time per channel");
    lv_obj_set_pos(s_sel_title, 14, 14);
    s_sel_info = make_label(info, &lv_font_montserrat_14, COL_DIM, "Tap a channel for details");
    lv_obj_set_pos(s_sel_info, 14, 48);
    s_controls = lv_obj_create(info);
    lv_obj_remove_style_all(s_controls);
    lv_obj_set_pos(s_controls, 14, 88);
    lv_obj_set_size(s_controls, CONTENT_W - 28, 56);
    lv_obj_add_flag(s_controls, LV_OBJ_FLAG_HIDDEN);
    make_button(s_controls, 0, 0, 64, 56, LV_SYMBOL_LEFT, COL_LINE, step_clicked, (void *)(intptr_t)-1);
    make_button(s_controls, 76, 0, 64, 56, LV_SYMBOL_RIGHT, COL_LINE, step_clicked, (void *)(intptr_t)1);
    make_button(s_controls, 152, 0, 168, 56, "Who is using it?", COL_ACCENT, open_clicked, NULL);
    make_button(s_controls, 332, 0, 100, 56, "Record", COL_LINE, capture_open_clicked, NULL);

    create_detail(scr);
    create_capture(scr);
}

void ui_refresh(void)
{
    if (!lvgl_port_lock(1000)) {
        return;
    }
    analyzer_snapshot(&s_snap);

    if (!lv_obj_has_flag(s_capture, LV_OBJ_FLAG_HIDDEN)) {
        show_capture();
    } else if (lv_obj_has_flag(s_detail, LV_OBJ_FLAG_HIDDEN)) {
        if (s_snap.sweeps) {
            lv_label_set_text_fmt(s_sweeps, "Sweep %d", (int)s_snap.sweeps);
        }
        show_summary();
        show_selection();
        for (size_t i = 0; i < BAND_COUNT; i++) {
            lv_obj_invalidate(s_bands[i].panel);
        }
    } else if (s_snap.status == ANALYZER_LISTENING && s_snap.listen_freq == s_snap.channels[s_selected].freq &&
               s_snap.seconds > 0) {
        show_detail();
    }
    lvgl_port_unlock();
}
