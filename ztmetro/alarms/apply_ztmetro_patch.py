#!/usr/bin/env python3
"""Surgically patch ztmetro.c (v0.2.3 on X662) to add 1:1 WP 8.1 Alarms integrations:
  1. 3-state TK_ALARMS Start Screen Live Tile (twin-bell icon, On badge, Alarms/time)
  2. Lock Screen upper-right 24h twin-bell alarm icon
  3. Top-anchored 60 FPS Alarm Ringing Overlay (above Lock Screen/Apps) with screen-wake,
     inline white/accent Snooze ListPicker, snooze & dismiss buttons
  4. ztmetro.ctl commands: alarm-ring, alarm-hide, alarm-icon
"""
import sys

def replace_once(src, old, new, label):
    cnt = src.count(old)
    if cnt != 1:
        raise RuntimeError(f"anchor '{label}' matched {cnt} times (expected 1)")
    return src.replace(old, new, 1)

def main():
    path = sys.argv[1]
    with open(path, "r", encoding="utf-8") as f:
        src = f.read()

    if "/* WP81_ALARMS_PATCH */" in src:
        print("ztmetro.c already patched with WP81_ALARMS_PATCH")
        return

    # 1. enum tile_kind
    src = replace_once(
        src,
        "\tTK_CLOCK,\t\t/* WP 8.1 Clock / Alarms tile */\n",
        "\tTK_CLOCK,\t\t/* WP 8.1 Clock / Alarms tile */\n"
        "\tTK_ALARMS,\t\t/* WP81_ALARMS_PATCH: 3-state WP 8.1 Alarms Live Tile */\n",
        "enum tile_kind",
    )

    # 2. struct zt_server fields
    src = replace_once(
        src,
        "\tstruct zt_layer dialog_layer;\n",
        "\tstruct zt_layer dialog_layer;\n"
        "\t/* WP 8.1 Alarms integration */\n"
        "\tbool alarm_soon;\n"
        "\tbool alarm_open;\n"
        "\tbool alarm_picker_open;\n"
        "\tbool alarm_picker_closing_dark;\n"
        "\tbool alarm_drawn_dark;\n"
        "\tfloat alarm_y;\n"
        "\tfloat alarm_picker_t;\n"
        "\tfloat alarm_drawn_t;\n"
        "\tfloat alarm_press_rx;\n"
        "\tdouble alarm_h;\n"
        "\tuint32_t alarm_id;\n"
        "\tuint32_t alarm_press_ms;\n"
        "\tuint32_t alarm_action_ms;\n"
        "\tint alarm_snooze_min;\n"
        "\tint alarm_press;\n"
        "\tint alarm_drawn_press;\n"
        "\tint alarm_pending_act;\n"
        "\tchar alarm_time[32];\n"
        "\tchar alarm_name[64];\n"
        "\tstruct zt_layer alarm_layer;\n",
        "struct zt_server dialog_layer",
    )

    # 2b. ROLE_ALARM touch role
    src = replace_once(
        src,
        "\tROLE_POWEROFF,\t/* dragging the WP 8.1 slide-to-power-off curtain */\n",
        "\tROLE_POWEROFF,\t/* dragging the WP 8.1 slide-to-power-off curtain */\n"
        "\tROLE_ALARM,\t/* interacting with the WP 8.1 alarm ringing overlay */\n",
        "enum touch_role ROLE_ALARM",
    )

    # 3. tile_classify + twin-bell helper + 3-state TK_ALARMS front
    twin_bell_helper = r'''
/* Crisp WP 8.1 white monochrome twin-bell alarm clock glyph. */
static void draw_twin_bell_icon(cairo_t *cr, double cx, double cy, double size) {
	double r = size * 0.34;
	double body_y = cy + size * 0.072;
	double lw = size * 0.082;
	if (lw < 1.3) lw = 1.3;
	cairo_save(cr);
	cairo_new_path(cr);
	cairo_set_source_rgb(cr, 1, 1, 1);
	/* Two solid ear-bells */
	for (int side = -1; side <= 1; side += 2) {
		double ang = side < 0 ? (-M_PI * 0.72) : (-M_PI * 0.28);
		double bx = cx + cos(ang) * (r * 1.29);
		double by = body_y + sin(ang) * (r * 1.29);
		cairo_save(cr);
		cairo_translate(cr, bx, by);
		cairo_rotate(cr, side * 0.62);
		cairo_arc(cr, 0, 0, r * 0.43, M_PI, 0);
		cairo_close_path(cr);
		cairo_fill(cr);
		cairo_restore(cr);
	}
	/* Circular clock face */
	cairo_set_line_width(cr, lw);
	cairo_new_path(cr);
	cairo_arc(cr, cx, body_y, r, 0, 2 * M_PI);
	cairo_stroke(cr);
	/* Crisp 90 deg L-shaped hands (12 and 3 o'clock) */
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_SQUARE);
	cairo_set_line_join(cr, CAIRO_LINE_JOIN_MITER);
	cairo_move_to(cr, cx, body_y - r * 0.56);
	cairo_line_to(cr, cx, body_y);
	cairo_line_to(cr, cx + r * 0.54, body_y);
	cairo_stroke(cr);
	cairo_restore(cr);
}

'''
    src = replace_once(
        src,
        "static enum tile_kind tile_classify(const struct tile *t) {\n",
        twin_bell_helper +
        "static enum tile_kind tile_classify(const struct tile *t) {\n"
        "\tif (strcasestr(t->command, \"ztalarms\") || strcasecmp(t->label, \"Alarms\") == 0) {\n"
        "\t\treturn TK_ALARMS;\n"
        "\t}\n",
        "tile_classify",
    )

    alarms_tile_front = r'''	if (t->kind == TK_ALARMS) {
		/* 3 exact WP 8.1 Alarms Live Tile states (front-only, never flips):
		 *  1. No active alarms: no badge, bottom-left "Alarms"
		 *  2. Active > 24h away: top-right "On", bottom-left "Alarms"
		 *  3. Active <= 24h away: top-right "On", bottom-left next time (e.g. "7:34 PM") */
		bool is_on = (t->live && strcasecmp(t->live_badge, "On") == 0);
		const char *label = (t->live && t->live_title[0]) ? t->live_title : "Alarms";
		if (t->size == TILE_SMALL) {
			draw_twin_bell_icon(cr, t->w * 0.5, t->h * 0.5, t->h * 0.58);
			if (is_on) {
				cairo_arc(cr, t->w - 10, 10, 3.5, 0, 2 * M_PI);
				cairo_fill(cr);
			}
			return;
		}
		draw_twin_bell_icon(cr, t->w * 0.5, t->h * 0.495, t->h * 0.415);
		cairo_set_source_rgb(cr, 1, 1, 1);
		if (is_on) {
			const char *on_txt = "On";
			const char *on_font = "Segoe UI, Selawik, Open Sans, sans-serif Bold";
			double os = t->h * 0.165;
			draw_text(cr, on_txt, on_font, os,
				t->w * (1.0 - 0.068) - text_width(on_txt, on_font, os),
				t->h * 0.015, 0, 0, false);
		}
		draw_text(cr, label, FONT_SEMIBOLD, t->h * 0.114,
			t->w * 0.072, t->h * 0.788, t->w * 0.856, 0, false);
		return;
	}

'''
    src = replace_once(
        src,
        "\tif (t->kind == TK_CLOCK) {\n\t\tt->clock_min = tm.tm_min;\n",
        alarms_tile_front + "\tif (t->kind == TK_CLOCK) {\n\t\tt->clock_min = tm.tm_min;\n",
        "draw_tile_wp81_front TK_CLOCK",
    )

    # 3b. Never flip/peek TK_ALARMS (all 3 WP 8.1 states display directly on front face)
    src = replace_once(
        src,
        "\tif (t->kind == TK_DISCORD_COUNT || t->kind == TK_PEOPLE || t->kind == TK_SPOTIFY) {\n",
        "\tif (t->kind == TK_DISCORD_COUNT || t->kind == TK_PEOPLE || t->kind == TK_SPOTIFY || t->kind == TK_ALARMS) {\n",
        "tile_has_back TK_ALARMS",
    )

    # 4. Forward-declare draw_lock_clock, screen_set, activity + sync alarm_soon in tile_signal_commit
    src = replace_once(
        src,
        "static enum tile_kind tile_classify(const struct tile *t) {\n",
        "static void draw_lock_clock(struct zt_server *server);\n"
        "static void screen_set(struct zt_server *server, bool on);\n"
        "static void activity(struct zt_server *server);\n\n"
        "static enum tile_kind tile_classify(const struct tile *t) {\n",
        "forward declarations",
    )
    src = replace_once(
        src,
        "\ttile_faces(server, i);\n}\n\n/* Signals that came as a file:",
        "\tif (t->kind == TK_ALARMS) {\n"
        "\t\tbool want = (t->live && (strcmp(t->live_lines[0], \"soon\") == 0 ||\n"
        "\t\t\t(strcasecmp(t->live_badge, \"On\") == 0 && t->live_title[0] &&\n"
        "\t\t\t strcasecmp(t->live_title, \"Alarms\") != 0)));\n"
        "\t\tif (want != server->alarm_soon) {\n"
        "\t\t\tserver->alarm_soon = want;\n"
        "\t\t\tif (server->width > 0 && server->lock_layer.tex) draw_lock_clock(server);\n"
        "\t\t\tdamage(server);\n"
        "\t\t}\n"
        "\t}\n"
        "\ttile_faces(server, i);\n}\n\n/* Signals that came as a file:",
        "tile_signal_commit sync alarm_soon",
    )

    # 5. Lock Screen upper-right 24h twin-bell alarm clock icon in draw_lock_clock
    src = replace_once(
        src,
        "\tstrftime(line, sizeof(line), \"%H:%M\", &tm);\n"
        "\tdraw_text(cr, line, FONT_LIGHT, 92, 16, H - 268, 0, 0, false);\n",
        "\tstrftime(line, sizeof(line), \"%H:%M\", &tm);\n"
        "\tdraw_text(cr, line, FONT_LIGHT, 92, 16, H - 268, 0, 0, false);\n"
        "\tif (server->alarm_soon) {\n"
        "\t\tdouble cw = text_width(line, FONT_LIGHT, 92);\n"
        "\t\tdraw_twin_bell_icon(cr, 16 + cw + 18, H - 268 + 34, 24);\n"
        "\t}\n",
        "draw_lock_clock alarm icon",
    )

    # 6. Alarm ringing overlay functions right before `#include "auth/prompt.c"`
    alarm_overlay_code = r'''
/* ---- WP 8.1 Alarm Ringing Overlay ---- */
static const int ALARM_SNOOZE_MINS[5] = { 5, 10, 20, 30, 60 };
static const char *const ALARM_SNOOZE_LABELS[5] = {
	"5 minutes", "10 minutes", "20 minutes", "30 minutes", "1 hour"
};

static int alarm_snooze_idx(int mins) {
	for (int i = 0; i < 5; i++) if (ALARM_SNOOZE_MINS[i] == mins) return i;
	return 1;
}

static void alarm_send_daemon(const char *cmd) {
	const char *rt = getenv("XDG_RUNTIME_DIR");
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0) return;
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/ztalarmsd.sock", rt ? rt : "/run/user/1000");
	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
		char line[128];
		int n = snprintf(line, sizeof(line), "%s\n", cmd);
		if (n > 0) (void)write(fd, line, (size_t)n);
	}
	close(fd);
}

static void alarm_layout(struct zt_server *server, double *out_h, double *out_box_y,
		double *out_box_h, double *out_btn_y, double *out_btn_h) {
	double h = (double)server->height;
	double rest_h = round(h * 0.44);
	if (rest_h < 340.0) rest_h = 340.0;
	if (rest_h > 410.0) rest_h = 410.0;
	double row_h = 46.0;
	double box_y = 196.0;
	double box_h = 42.0 + (5.0 * row_h - 42.0) * (double)server->alarm_picker_t;
	double exp_h = box_y + 5.0 * row_h + 96.0;
	if (exp_h > h - 40.0) exp_h = h - 40.0;
	double panel_h = rest_h + (exp_h - rest_h) * (double)server->alarm_picker_t;
	double btn_h = 44.0;
	double btn_y = panel_h - 24.0 - btn_h;
	if (out_h) *out_h = panel_h;
	if (out_box_y) *out_box_y = box_y;
	if (out_box_h) *out_box_h = box_h;
	if (out_btn_y) *out_btn_y = btn_y;
	if (out_btn_h) *out_btn_h = btn_h;
}

static void draw_alarm_overlay(struct zt_server *server) {
	if (server->width <= 0 || server->height <= 0) return;
	double w = (double)server->width;
	double panel_h, box_y, box_h, btn_y, btn_h;
	alarm_layout(server, &panel_h, &box_y, &box_h, &btn_y, &btn_h);
	server->alarm_h = panel_h;

	double pad = 18.0;
	double cw = w - 2.0 * pad;
	cairo_t *cr;
	struct zt_buffer *buffer = zt_buffer_create(server, (int)w, (int)ceil(panel_h), &cr);

	/* Flat #1F1F1F surface, sharp 90 deg corners */
	cairo_set_source_rgb(cr, 0x1F / 255.0, 0x1F / 255.0, 0x1F / 255.0);
	cairo_paint(cr);

	/* White status bar at top */
	status_row(server, cr, false, false, false, -1);

	cairo_set_source_rgb(cr, 1, 1, 1);
	draw_text(cr, "Alarm", FONT_SEMIBOLD, 26, pad, 56, cw, 0, false);
	draw_text(cr, server->alarm_time[0] ? server->alarm_time : "7:00 AM", FONT_REGULAR, 17, pad, 108, cw, 0, false);
	draw_text(cr, server->alarm_name[0] ? server->alarm_name : "Alarm", FONT_REGULAR, 17, pad, 130, cw, 0, false);

	cairo_set_source_rgb(cr, 0x99 / 255.0, 0x99 / 255.0, 0x99 / 255.0);
	draw_text(cr, "Snooze for", FONT_REGULAR, 14, pad, 172, cw, 0, false);

	/* Snooze box / inline white + accent ListPicker (1:1 with ztalarms.c) */
	double ar = ((server->accent >> 16) & 0xff) / 255.0;
	double ag = ((server->accent >> 8) & 0xff) / 255.0;
	double ab = (server->accent & 0xff) / 255.0;
	if (server->alarm_picker_t <= 0.001f) {
		bool box_pressed = (server->alarm_press == 1);
		cairo_save(cr);
		if (box_pressed) {
			double cx = pad + cw * 0.5;
			double cy = box_y + box_h * 0.5;
			double sgn = (0.5 - (double)server->alarm_press_rx) * 2.0;
			cairo_matrix_t m;
			cairo_matrix_init_translate(&m, cx, cy);
			cairo_matrix_rotate(&m, -sgn * 0.018);
			cairo_matrix_scale(&m, 0.990, 0.985);
			cairo_matrix_translate(&m, -cx, -cy);
			cairo_transform(cr, &m);
		}
		if (box_pressed) cairo_set_source_rgb(cr, ar, ag, ab);
		else cairo_set_source_rgb(cr, 0x1F / 255.0, 0x1F / 255.0, 0x1F / 255.0);
		cairo_rectangle(cr, pad, box_y, cw, box_h);
		cairo_fill(cr);
		cairo_set_source_rgb(cr, 1, 1, 1);
		cairo_set_line_width(cr, 2.5);
		cairo_rectangle(cr, pad + 1.25, box_y + 1.25, cw - 2.5, box_h - 2.5);
		cairo_stroke(cr);
		draw_text(cr, ALARM_SNOOZE_LABELS[alarm_snooze_idx(server->alarm_snooze_min)],
			FONT_REGULAR, 19, pad + 10.0, box_y + 9.0, cw - 20.0, 0, false);
		cairo_restore(cr);
	} else {
		bool dark_flash = server->alarm_picker_closing_dark;
		double exp_h = 5.0 * 46.0;
		int sel = alarm_snooze_idx(server->alarm_snooze_min);
		double max_off = exp_h - box_h;
		double frac = (double)sel / 4.0;
		double view_off = (max_off > 0.0) ? (max_off * frac) : 0.0;
		if (dark_flash) cairo_set_source_rgb(cr, 0, 0, 0);
		else cairo_set_source_rgb(cr, 1, 1, 1);
		cairo_rectangle(cr, pad, box_y, cw, box_h);
		cairo_fill(cr);
		cairo_save(cr);
		cairo_rectangle(cr, pad, box_y, cw, box_h);
		cairo_clip(cr);
		for (int i = 0; i < 5; i++) {
			double iy = box_y + i * 46.0 - view_off;
			if (dark_flash) cairo_set_source_rgb(cr, 1, 1, 1);
			else if (i == sel) cairo_set_source_rgb(cr, ar, ag, ab);
			else cairo_set_source_rgb(cr, 0, 0, 0);
			draw_text(cr, ALARM_SNOOZE_LABELS[i], FONT_REGULAR, 19,
				pad + 12.0, iy + 11.0, cw - 24.0, 0, false);
		}
		cairo_restore(cr);
		if (dark_flash) cairo_set_source_rgb(cr, 1, 1, 1);
		else cairo_set_source_rgb(cr, ar, ag, ab);
		cairo_set_line_width(cr, 2.5);
		cairo_rectangle(cr, pad + 1.25, box_y + 1.25, cw - 2.5, box_h - 2.5);
		cairo_stroke(cr);
	}

	/* Side-by-side sharp white-bordered action buttons: snooze | dismiss */
	double bgap = 14.0;
	double bw = (cw - bgap) * 0.5;
	for (int b = 0; b < 2; b++) {
		double bx = pad + b * (bw + bgap);
		bool held = (server->alarm_press == (b == 0 ? 2 : 3));
		if (held) cairo_set_source_rgb(cr, ar, ag, ab);
		else cairo_set_source_rgb(cr, 0x1F / 255.0, 0x1F / 255.0, 0x1F / 255.0);
		cairo_rectangle(cr, bx, btn_y, bw, btn_h);
		cairo_fill(cr);
		cairo_set_source_rgb(cr, 1, 1, 1);
		cairo_set_line_width(cr, 2.5);
		cairo_rectangle(cr, bx + 1.25, btn_y + 1.25, bw - 2.5, btn_h - 2.5);
		cairo_stroke(cr);
		draw_text(cr, b == 0 ? "snooze" : "dismiss", FONT_SEMIBOLD, 17, bx, btn_y, bw, btn_h, true);
	}

	server->alarm_drawn_t = server->alarm_picker_t;
	server->alarm_drawn_dark = server->alarm_picker_closing_dark;
	server->alarm_drawn_press = server->alarm_press;
	zt_buffer_show(server, &server->alarm_layer, buffer, cr, (int)w, (int)ceil(panel_h));
}

static int alarm_hit_control(struct zt_server *server, double px, double py) {
	double panel_h, box_y, box_h, btn_y, btn_h;
	alarm_layout(server, &panel_h, &box_y, &box_h, &btn_y, &btn_h);
	double pad = 18.0, cw = (double)server->width - 2.0 * pad;
	double local_y = py - (double)server->alarm_y;
	if (!server->alarm_picker_open && px >= pad && px <= pad + cw && local_y >= box_y && local_y <= box_y + box_h)
		return 1;
	double bgap = 14.0, bw = (cw - bgap) * 0.5;
	if (local_y >= btn_y && local_y <= btn_y + btn_h) {
		if (px >= pad && px <= pad + bw) return 2;
		if (px >= pad + bw + bgap && px <= pad + cw) return 3;
	}
	return 0;
}

static void alarm_exec_action(struct zt_server *server, int act) {
	server->alarm_pending_act = 0;
	server->alarm_press = 0;
	if (act == 1) {
		server->alarm_picker_open = true;
		server->alarm_picker_closing_dark = false;
		animate(server, &server->alarm_picker_t, 1.0f, 200, 0, false);
		draw_alarm_overlay(server);
		damage(server);
	} else if (act == 2) {
		char cmd[64];
		snprintf(cmd, sizeof(cmd), "snooze %u %d", server->alarm_id, server->alarm_snooze_min);
		alarm_send_daemon(cmd);
		alarm_hide(server);
	} else if (act == 3) {
		char cmd[64];
		snprintf(cmd, sizeof(cmd), "dismiss %u", server->alarm_id);
		alarm_send_daemon(cmd);
		alarm_hide(server);
	}
}

static void alarm_show(struct zt_server *server, uint32_t id, const char *time_s,
		const char *name_s, int snooze_min) {
	server->alarm_id = id;
	snprintf(server->alarm_time, sizeof(server->alarm_time), "%s", time_s ? time_s : "Alarm");
	snprintf(server->alarm_name, sizeof(server->alarm_name), "%s", name_s ? name_s : "Alarm");
	server->alarm_snooze_min = ALARM_SNOOZE_MINS[alarm_snooze_idx(snooze_min)];
	server->alarm_picker_open = false;
	server->alarm_picker_closing_dark = false;
	server->alarm_picker_t = 0.0f;
	server->alarm_press = 0;
	server->alarm_pending_act = 0;
	server->alarm_open = true;

	/* Wake display immediately if off/asleep */
	screen_set(server, true);
	activity(server);

	double h;
	alarm_layout(server, &h, NULL, NULL, NULL, NULL);
	server->alarm_h = h;
	server->alarm_y = (float)-h;
	draw_alarm_overlay(server);
	animate(server, &server->alarm_y, 0.0f, 240, 0, false);
	hap(server, HAP_TAP, HG_SYSTEM);
	damage(server);
}

static void alarm_hide(struct zt_server *server) {
	if (!server->alarm_open) return;
	server->alarm_open = false;
	server->alarm_picker_open = false;
	server->alarm_picker_closing_dark = false;
	server->alarm_press = 0;
	server->alarm_pending_act = 0;
	animate(server, &server->alarm_y, (float)-server->alarm_h - 8.0f, 180, 0, false);
	damage(server);
}

'''
    src = replace_once(
        src,
        '#include "auth/prompt.c"\n',
        alarm_overlay_code + '#include "auth/prompt.c"\n',
        "alarm_overlay_code before auth/prompt.c",
    )

    # 7. Touch routing at top of touch_down (right after poweroff)
    alarm_touch = r'''	if (server->alarm_open) {
		if (server->alarm_pending_act != 0) {
			p->role = ROLE_NONE;
			return;
		}
		double panel_h, box_y, box_h, btn_y, btn_h;
		alarm_layout(server, &panel_h, &box_y, &box_h, &btn_y, &btn_h);
		double pad = 18.0, cw = (double)server->width - 2.0 * pad;
		double local_y = py - (double)server->alarm_y;
		if (server->alarm_picker_open) {
			if (px >= pad && px <= pad + cw && local_y >= box_y && local_y < box_y + 5.0 * 46.0) {
				int idx = (int)((local_y - box_y) / 46.0);
				if (idx >= 0 && idx < 5) {
					server->alarm_snooze_min = ALARM_SNOOZE_MINS[idx];
					hap(server, HAP_TAP, HG_SYSTEM);
				}
			}
			server->alarm_picker_open = false;
			server->alarm_picker_closing_dark = true;
			animate(server, &server->alarm_picker_t, 0.0f, 200, 0, false);
			draw_alarm_overlay(server);
			damage(server);
			p->role = ROLE_NONE;
			return;
		}
		int hit = alarm_hit_control(server, px, py);
		if (hit > 0) {
			server->alarm_press = hit;
			server->alarm_press_rx = (float)fmax(0.0, fmin(1.0, (px - pad) / (cw > 1.0 ? cw : 1.0)));
			server->alarm_press_ms = now_ms();
			p->role = ROLE_ALARM;
			draw_alarm_overlay(server);
			damage(server);
			return;
		}
		p->role = ROLE_NONE;
		return;
	}
'''
    src = replace_once(
        src,
        "\tif (server->poweroff_state != PO_OFF) {\n\t\tp->role = ROLE_NONE;\n\t\treturn;\n\t}\n",
        "\tif (server->poweroff_state != PO_OFF) {\n\t\tp->role = ROLE_NONE;\n\t\treturn;\n\t}\n" + alarm_touch,
        "touch_down alarm_open",
    )

    # 7b. touch_update & touch_end for ROLE_ALARM (accent press fill + tilt + release fire)
    alarm_touch_upd = r'''	case ROLE_ALARM: {
		if (!server->alarm_open || server->alarm_pending_act != 0) break;
		int hit = alarm_hit_control(server, px, py);
		if (hit != server->alarm_press) {
			server->alarm_press = (hit == 0) ? 0 : hit;
			draw_alarm_overlay(server);
			damage(server);
		}
		return;
	}
'''
    src = replace_once(
        src,
        "\tcase ROLE_POWEROFF: {\n\t\tfloat dt = (float)(int32_t)(time - p->t_last);\n",
        alarm_touch_upd + "\tcase ROLE_POWEROFF: {\n\t\tfloat dt = (float)(int32_t)(time - p->t_last);\n",
        "touch_update ROLE_ALARM",
    )

    alarm_touch_end = r'''	case ROLE_ALARM: {
		int act = server->alarm_press;
		if (!server->alarm_open || cancelled || act == 0) {
			server->alarm_press = 0;
			if (server->alarm_open) { draw_alarm_overlay(server); damage(server); }
			break;
		}
		int hit = alarm_hit_control(server, p->px, p->py);
		if (hit != act) {
			server->alarm_press = 0;
			draw_alarm_overlay(server);
			damage(server);
			break;
		}
		hap(server, HAP_TAP, HG_SYSTEM);
		uint32_t now = now_ms();
		if (now - server->alarm_press_ms >= 80) {
			alarm_exec_action(server, act);
		} else {
			server->alarm_pending_act = act;
			server->alarm_action_ms = server->alarm_press_ms + 80;
			motion_lease(server->alarm_action_ms + 80);
			damage(server);
		}
		break;
	}
'''
    src = replace_once(
        src,
        "\tcase ROLE_POWEROFF: {\n\t\tif (server->poweroff_state != PO_OPEN) break;\n",
        alarm_touch_end + "\tcase ROLE_POWEROFF: {\n\t\tif (server->poweroff_state != PO_OPEN) break;\n",
        "touch_end ROLE_ALARM",
    )

    # 8. ctl_handle commands: alarm-ring, alarm-hide, alarm-icon
    alarm_ctl = r'''	} else if (strncmp(line, "alarm-ring ", 11) == 0) {
		char *f[4] = { line + 11, "", "", "10" };
		for (int k = 1; k < 4; k++) {
			char *bar = strchr(f[k - 1], '|');
			if (!bar) break;
			*bar = 0;
			f[k] = bar + 1;
		}
		alarm_show(server, (uint32_t)strtoul(f[0], NULL, 10), f[1], f[2], atoi(f[3]));
	} else if (strcmp(line, "alarm-hide") == 0) {
		alarm_hide(server);
	} else if (strncmp(line, "alarm-picker ", 13) == 0) {
		server->alarm_picker_open = (atoi(line + 13) != 0);
		server->alarm_picker_closing_dark = !server->alarm_picker_open;
		animate(server, &server->alarm_picker_t, server->alarm_picker_open ? 1.0f : 0.0f, 200, 0, false);
		draw_alarm_overlay(server);
		damage(server);
	} else if (strncmp(line, "alarm-press ", 12) == 0) {
		server->alarm_press = atoi(line + 12);
		server->alarm_press_rx = 0.25f;
		draw_alarm_overlay(server);
		damage(server);
	} else if (strncmp(line, "alarm-icon ", 11) == 0) {
		bool want = (atoi(line + 11) != 0);
		if (want != server->alarm_soon) {
			server->alarm_soon = want;
			if (server->width > 0 && server->lock_layer.tex) draw_lock_clock(server);
			damage(server);
		}
'''
    src = replace_once(
        src,
        "\t} else if (strncmp(line, \"dialog_close\", 12) == 0) {\n\t\tdialog_close(server);\n",
        "\t} else if (strncmp(line, \"dialog_close\", 12) == 0) {\n\t\tdialog_close(server);\n" + alarm_ctl,
        "ctl_handle alarm commands",
    )

    # 9. Render alarm overlay above lock screen/apps/poweroff (right before record_until/screenshot_pending)
    alarm_render = r'''	if (server->alarm_pending_act != 0 && (int32_t)(now - server->alarm_action_ms) >= 0) {
		alarm_exec_action(server, server->alarm_pending_act);
	}
	if (server->alarm_open || (server->alarm_layer.tex && server->alarm_y > -(float)server->alarm_h + 1.0f)) {
		if (server->alarm_picker_t <= 0.001f && !server->alarm_picker_open) {
			server->alarm_picker_closing_dark = false;
		}
		if (fabsf(server->alarm_picker_t - server->alarm_drawn_t) > 0.0005f ||
				server->alarm_picker_closing_dark != server->alarm_drawn_dark ||
				server->alarm_press != server->alarm_drawn_press) {
			draw_alarm_overlay(server);
		}
		if (server->alarm_pending_act != 0) {
			damage(server);
		}
		glDisable(GL_SCISSOR_TEST);
		glDisable(GL_DEPTH_TEST);
		glEnable(GL_BLEND);
		glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
		server->alpha_mul = 1.0f;
		server->quad_reveal = 1.0f;
		server->quad_key[3] = 0.0f;
		float t = server->alarm_h > 0.0 ? (server->alarm_y + (float)server->alarm_h) / (float)server->alarm_h : 0.0f;
		if (t > 0.01f) {
			float sm[16];
			mat_identity(sm);
			mat_scale(sm, server->width, server->height);
			quad(server, GL_TEXTURE_2D, server->black_tex, sm, 0.58f * fminf(1.0f, t), false, false, 1.0f, 1.0f);
		}
		if (server->alarm_layer.tex) {
			layer_draw(server, &server->alarm_layer, 0, roundf(server->alarm_y * server->scale) / server->scale, 1.0f);
		}
	}
'''
    src = replace_once(
        src,
        "\tif (server->record_until && (int32_t)(server->record_until - now) > 0) {\n",
        alarm_render + "\tif (server->record_until && (int32_t)(server->record_until - now) > 0) {\n",
        "render alarm overlay",
    )

    # 10. Init alarm defaults in main()
    src = replace_once(
        src,
        "\tserver.dialog_y = -240.0f;\n",
        "\tserver.dialog_y = -240.0f;\n"
        "\tserver.alarm_h = 400.0;\n"
        "\tserver.alarm_y = -420.0f;\n"
        "\tserver.alarm_snooze_min = 10;\n",
        "init alarm defaults",
    )

    with open(path, "w", encoding="utf-8") as f:
        f.write(src)
    print("Patched ztmetro.c successfully.")

if __name__ == "__main__":
    main()
