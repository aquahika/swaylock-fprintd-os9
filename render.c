#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <stdlib.h>
#include <time.h>
#include <wayland-client.h>
#include "cairo.h"
#include "background-image.h"
#include "swaylock.h"
#include "log.h"
#include "loop.h"

#define M_PI 3.14159265358979323846
const float TYPE_INDICATOR_RANGE = M_PI / 3.0f;
const float TYPE_INDICATOR_BORDER_THICKNESS = M_PI / 128.0f;

static void set_color_for_state(cairo_t *cairo, struct swaylock_state *state,
		struct swaylock_colorset *colorset) {
	if (state->input_state == INPUT_STATE_CLEAR) {
		cairo_set_source_u32(cairo, colorset->cleared);
	} else if (state->auth_state == AUTH_STATE_VALIDATING) {
		cairo_set_source_u32(cairo, colorset->verifying);
	} else if (state->auth_state == AUTH_STATE_INVALID ||
			state->auth_state == AUTH_STATE_FINGERPRINT_INVALID) {
		cairo_set_source_u32(cairo, colorset->wrong);
	} else {
		if (state->xkb.caps_lock && state->args.show_caps_lock_indicator) {
			cairo_set_source_u32(cairo, colorset->caps_lock);
		} else if (state->xkb.caps_lock && !state->args.show_caps_lock_indicator &&
				state->args.show_caps_lock_text) {
			uint32_t inputtextcolor = state->args.colors.text.input;
			state->args.colors.text.input = state->args.colors.text.caps_lock;
			cairo_set_source_u32(cairo, colorset->input);
			state->args.colors.text.input = inputtextcolor;
		} else {
			cairo_set_source_u32(cairo, colorset->input);
		}
	}
}

void render_frame_background(struct swaylock_surface *surface) {
	struct swaylock_state *state = surface->state;

	int buffer_width = surface->width * surface->scale;
	int buffer_height = surface->height * surface->scale;
	if (buffer_width == 0 || buffer_height == 0) {
		return; // not yet configured
	}

	wl_surface_set_buffer_scale(surface->surface, surface->scale);

	if (buffer_width != surface->last_buffer_width ||
			buffer_height != surface->last_buffer_height) {
		struct pool_buffer buffer;
		if (!create_buffer(state->shm, &buffer, buffer_width, buffer_height,
				WL_SHM_FORMAT_ARGB8888)) {
			swaylock_log(LOG_ERROR,
				"Failed to create new buffer for frame background.");
			return;
		}

		cairo_t *cairo = buffer.cairo;
		cairo_set_antialias(cairo, CAIRO_ANTIALIAS_BEST);

		cairo_save(cairo);
		cairo_set_operator(cairo, CAIRO_OPERATOR_SOURCE);
		cairo_set_source_u32(cairo, state->args.colors.background);
		cairo_paint(cairo);
		if (surface->image && state->args.mode != BACKGROUND_MODE_SOLID_COLOR) {
			cairo_set_operator(cairo, CAIRO_OPERATOR_OVER);
			render_background_image(cairo, surface->image,
				state->args.mode, buffer_width, buffer_height);
		}
		cairo_restore(cairo);
		cairo_identity_matrix(cairo);

		wl_surface_attach(surface->surface, buffer.buffer, 0, 0);
		wl_surface_damage_buffer(surface->surface, 0, 0, INT32_MAX, INT32_MAX);
		wl_surface_commit(surface->surface);
		destroy_buffer(&buffer);

		surface->last_buffer_width = buffer_width;
		surface->last_buffer_height = buffer_height;
	} else {
		wl_surface_commit(surface->surface);
	}
}

static void configure_font_drawing(cairo_t *cairo, struct swaylock_state *state,
		enum wl_output_subpixel subpixel, int arc_radius) {
	cairo_font_options_t *fo = cairo_font_options_create();
	cairo_font_options_set_hint_style(fo, CAIRO_HINT_STYLE_FULL);
	cairo_font_options_set_antialias(fo, CAIRO_ANTIALIAS_SUBPIXEL);
	cairo_font_options_set_subpixel_order(fo, to_cairo_subpixel_order(subpixel));

	cairo_set_font_options(cairo, fo);
	cairo_select_font_face(cairo, state->args.font,
		CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
	if (state->args.font_size > 0) {
		cairo_set_font_size(cairo, state->args.font_size);
	} else {
		cairo_set_font_size(cairo, arc_radius / 3.0f);
	}
	cairo_font_options_destroy(fo);
}

static void commit_indicator(struct swaylock_surface *surface,
		struct pool_buffer *buffer, int subsurf_xpos, int subsurf_ypos) {
	wl_subsurface_set_position(surface->subsurface, subsurf_xpos, subsurf_ypos);

	wl_surface_set_buffer_scale(surface->child, surface->scale);
	wl_surface_attach(surface->child, buffer->buffer, 0, 0);
	wl_surface_damage_buffer(surface->child, 0, 0, INT32_MAX, INT32_MAX);
	wl_surface_commit(surface->child);

	wl_surface_commit(surface->surface);
}

#define SHAKE_MS 480
#define SHAKE_STEP_MS 16

static void shake_step(void *data) {
	struct swaylock_state *state = data;
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	int64_t now = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
	if (state->shake_start == 0) {
		state->shake_start = now;
	}

	double t = (double)(now - state->shake_start) / SHAKE_MS;
	if (t < 1) {
		state->shake_offset = lround(10 * sin(2 * M_PI * 4 * t) * (1 - t) * (1 - t));
		state->shake_timer = loop_add_timer(state->eventloop, SHAKE_STEP_MS,
			shake_step, state);
	} else {
		state->shake_offset = 0;
		state->shake_timer = NULL;
	}
	damage_state(state);
}

void start_shake(struct swaylock_state *state) {
	if (state->args.indicator_style != INDICATOR_STYLE_CLASSIC) {
		return;
	}
	if (state->shake_timer) {
		loop_remove_timer(state->eventloop, state->shake_timer);
	}
	// The clock starts at the first step: the fingerprint code blocks on D-Bus
	// right after a failed match, which would otherwise eat the animation
	state->shake_start = 0;
	state->shake_timer = loop_add_timer(state->eventloop, SHAKE_STEP_MS,
		shake_step, state);
}

// Fills the pixels from (x1, y1) to (x2, y2), both inclusive
static void fill_px(cairo_t *cairo, uint32_t color, int x1, int y1, int x2, int y2) {
	cairo_set_source_u32(cairo, color);
	cairo_rectangle(cairo, x1, y1, x2 - x1 + 1, y2 - y1 + 1);
	cairo_fill(cairo);
}

// Outlines the same area, drawing every pixel once as colors may be translucent
static void outline_px(cairo_t *cairo, uint32_t color, int x1, int y1, int x2, int y2) {
	fill_px(cairo, color, x1, y1, x2, y1);
	fill_px(cairo, color, x1, y2, x2, y2);
	fill_px(cairo, color, x1, y1 + 1, x1, y2 - 1);
	fill_px(cairo, color, x2, y1 + 1, x2, y2 - 1);
}

#define BLACK 0x000000FF
#define WHITE 0xFFFFFFFF
#define DW 300 // dialog size
#define DH 96
#define FX 64 // password field
#define FY 44
#define FW 214
#define FH 24
#define MAX_DOTS ((FW - 13 - 5) / 12 + 1)

static void draw_classic(cairo_t *cairo, struct swaylock_state *state) {
	// Shadow, body and bevel
	fill_px(cairo, 0x00000066, 2, 2, DW + 1, DH + 1);
	fill_px(cairo, 0xDDDDDDFF, 0, 0, DW - 1, DH - 1);
	outline_px(cairo, BLACK, 0, 0, DW - 1, DH - 1);
	fill_px(cairo, WHITE, 1, 1, DW - 2, 1);
	fill_px(cairo, WHITE, 1, 1, 1, DH - 2);
	fill_px(cairo, 0x888888FF, 2, DH - 2, DW - 2, DH - 2);
	fill_px(cairo, 0x888888FF, DW - 2, 2, DW - 2, DH - 2);

	// Title bar
	for (int y = 5; y <= 16; ++y) {
		fill_px(cairo, y % 2 ? 0xDDDDDDFF : 0xAAAAAAFF, 28, y, DW - 5, y);
	}
	fill_px(cairo, 0xCCCCCCFF, 9, 5, 20, 16);
	outline_px(cairo, BLACK, 9, 5, 20, 16);
	fill_px(cairo, WHITE, 10, 6, 19, 6);
	fill_px(cairo, WHITE, 10, 6, 10, 15);
	fill_px(cairo, 0x999999FF, 11, 15, 19, 15);
	fill_px(cairo, 0x999999FF, 19, 7, 19, 15);
	fill_px(cairo, 0x888888FF, 2, 21, DW - 3, 21);
	fill_px(cairo, WHITE, 2, 22, DW - 3, 22);

	// Padlock
	cairo_save(cairo);
	cairo_translate(cairo, 18, 40);
	fill_px(cairo, BLACK, 12, 3, 19, 4);
	fill_px(cairo, BLACK, 10, 5, 11, 6);
	fill_px(cairo, BLACK, 20, 5, 21, 6);
	fill_px(cairo, BLACK, 9, 6, 11, 14);
	fill_px(cairo, BLACK, 20, 6, 22, 14);
	fill_px(cairo, BLACK, 11, 4, 11, 4);
	fill_px(cairo, BLACK, 20, 4, 20, 4);
	fill_px(cairo, 0xEEEEEEFF, 5, 14, 26, 29);
	outline_px(cairo, BLACK, 5, 14, 26, 29);
	fill_px(cairo, WHITE, 6, 15, 25, 15);
	fill_px(cairo, WHITE, 6, 15, 6, 28);
	fill_px(cairo, 0xAAAAAAFF, 7, 28, 25, 28);
	fill_px(cairo, 0xAAAAAAFF, 25, 16, 25, 28);
	fill_px(cairo, BLACK, 14, 18, 17, 21);
	fill_px(cairo, BLACK, 15, 21, 16, 25);
	cairo_restore(cairo);

	// Password field
	bool wrong = state->auth_state == AUTH_STATE_INVALID ||
		state->auth_state == AUTH_STATE_FINGERPRINT_INVALID;
	uint32_t border = BLACK;
	if (wrong) {
		border = state->args.colors.ring.wrong;
	} else if (state->xkb.caps_lock && state->args.show_caps_lock_indicator) {
		border = state->args.colors.ring.caps_lock;
	}
	fill_px(cairo, 0x888888FF, FX, FY, FX + FW, FY);
	fill_px(cairo, 0x888888FF, FX, FY, FX, FY + FH);
	fill_px(cairo, WHITE, FX + 1, FY + FH, FX + FW, FY + FH);
	fill_px(cairo, WHITE, FX + FW, FY + 1, FX + FW, FY + FH);
	fill_px(cairo, wrong ? 0xFFF0EFFF : WHITE,
		FX + 1, FY + 1, FX + FW - 1, FY + FH - 1);
	outline_px(cairo, border, FX + 1, FY + 1, FX + FW - 1, FY + FH - 1);
	if (wrong) {
		outline_px(cairo, border, FX + 2, FY + 2, FX + FW - 2, FY + FH - 2);
	}

	// One dot per character
	bool validating = state->auth_state == AUTH_STATE_VALIDATING;
	size_t dots = validating ? state->submitted_chars :
		password_chars(&state->password);
	cairo_set_antialias(cairo, CAIRO_ANTIALIAS_BEST);
	cairo_set_source_u32(cairo, validating ? 0x888888FF : BLACK);
	for (size_t i = 0; i < dots && i < MAX_DOTS; ++i) {
		cairo_arc(cairo, FX + 13 + i * 12 + 0.5, FY + 12 + 0.5, 3, 0, 2 * M_PI);
		cairo_fill(cairo);
	}
}

static void render_frame_classic(struct swaylock_surface *surface) {
	struct swaylock_state *state = surface->state;
	struct pool_buffer *buffer = get_next_buffer(state->shm,
			surface->indicator_buffers,
			(DW + 2) * surface->scale, (DH + 2) * surface->scale);
	if (buffer == NULL) {
		// Commit the pending frame callback and retry then, as otherwise it
		// would never fire and the dialog would stop updating
		damage_surface(surface);
		wl_surface_commit(surface->surface);
		return;
	}

	cairo_t *cairo = buffer->cairo;
	cairo_identity_matrix(cairo);
	cairo_save(cairo);
	cairo_set_source_rgba(cairo, 0, 0, 0, 0);
	cairo_set_operator(cairo, CAIRO_OPERATOR_SOURCE);
	cairo_paint(cairo);
	cairo_restore(cairo);

	cairo_set_antialias(cairo, CAIRO_ANTIALIAS_NONE);
	cairo_scale(cairo, surface->scale, surface->scale);
	draw_classic(cairo, state);

	commit_indicator(surface, buffer,
		(int)surface->width / 2 - DW / 2 + state->shake_offset,
		(int)surface->height / 2 - DH / 2);
}

void render_frame(struct swaylock_surface *surface) {
	struct swaylock_state *state = surface->state;

	if (state->args.indicator_style == INDICATOR_STYLE_CLASSIC) {
		render_frame_classic(surface);
		return;
	}

	// First, compute the text that will be drawn, if any, since this
	// determines the size/positioning of the surface

	char attempts[4]; // like i3lock: count no more than 999
	char *text = NULL;
	const char *layout_text = NULL;

	bool draw_indicator = state->args.show_indicator &&
		(state->auth_state != AUTH_STATE_IDLE ||
			state->input_state != INPUT_STATE_IDLE ||
			state->args.indicator_idle_visible);

	if (draw_indicator) {
		if (state->input_state == INPUT_STATE_CLEAR) {
			// This message has highest priority
			text = "Cleared";
		} else if (state->auth_state == AUTH_STATE_VALIDATING) {
			text = "Verifying";
		} else if (state->auth_state == AUTH_STATE_FINGERPRINT ||
				state->auth_state == AUTH_STATE_FINGERPRINT_INVALID) {
			text = state->fingerprint_msg;
		} else if (state->auth_state == AUTH_STATE_INVALID) {
			text = "Wrong";
		} else {
			// Caps Lock has higher priority
			if (state->xkb.caps_lock && state->args.show_caps_lock_text) {
				text = "Caps Lock";
			} else if (state->args.show_failed_attempts &&
					state->failed_attempts > 0) {
				if (state->failed_attempts > 999) {
					text = "999+";
				} else {
					snprintf(attempts, sizeof(attempts), "%d", state->failed_attempts);
					text = attempts;
				}
			}

			xkb_layout_index_t num_layout = xkb_keymap_num_layouts(state->xkb.keymap);
			if (!state->args.hide_keyboard_layout &&
					(state->args.show_keyboard_layout || num_layout > 1)) {
				xkb_layout_index_t curr_layout = 0;

				// advance to the first active layout (if any)
				while (curr_layout < num_layout &&
					xkb_state_layout_index_is_active(state->xkb.state,
						curr_layout, XKB_STATE_LAYOUT_EFFECTIVE) != 1) {
					++curr_layout;
				}
				// will handle invalid index if none are active
				layout_text = xkb_keymap_layout_get_name(state->xkb.keymap, curr_layout);
			}
		}
	}

	// Compute the size of the buffer needed
	int arc_radius = state->args.radius * surface->scale;
	int arc_thickness = state->args.thickness * surface->scale;
	int buffer_diameter = (arc_radius + arc_thickness) * 2;
	int buffer_width = buffer_diameter;
	int buffer_height = buffer_diameter;
	// The message goes below the ring's outer edge, the layout box below that
	int text_gap = 16 * surface->scale;
	int text_top = buffer_diameter - arc_thickness / 2 + text_gap;
	double layout_top = buffer_diameter;

	if (text || layout_text) {
		cairo_set_antialias(state->test_cairo, CAIRO_ANTIALIAS_BEST);
		configure_font_drawing(state->test_cairo, state, surface->subpixel, arc_radius);

		if (text) {
			cairo_text_extents_t extents;
			cairo_font_extents_t fe;
			cairo_text_extents(state->test_cairo, text, &extents);
			cairo_font_extents(state->test_cairo, &fe);
			buffer_height += text_gap + fe.height;
			layout_top = text_top + fe.height;
			if (buffer_width < extents.width) {
				buffer_width = extents.width;
			}
		}
		if (layout_text) {
			cairo_text_extents_t extents;
			cairo_font_extents_t fe;
			double box_padding = 4.0 * surface->scale;
			cairo_text_extents(state->test_cairo, layout_text, &extents);
			cairo_font_extents(state->test_cairo, &fe);
			buffer_height += fe.height + 2 * box_padding;
			if (buffer_width < extents.width + 2 * box_padding) {
				buffer_width = extents.width + 2 * box_padding;
			}
		}
	}
	// Ensure buffer size is multiple of buffer scale - required by protocol
	buffer_height += surface->scale - (buffer_height % surface->scale);
	buffer_width += surface->scale - (buffer_width % surface->scale);

	int subsurf_xpos;
	int subsurf_ypos;

	// Center the indicator unless overridden by the user
	if (state->args.override_indicator_x_position) {
		subsurf_xpos = state->args.indicator_x_position -
			buffer_width / (2 * surface->scale) + 2 / surface->scale;
	} else {
		subsurf_xpos = surface->width / 2 -
			buffer_width / (2 * surface->scale) + 2 / surface->scale;
	}

	if (state->args.override_indicator_y_position) {
		subsurf_ypos = state->args.indicator_y_position -
			(state->args.radius + state->args.thickness);
	} else {
		subsurf_ypos = surface->height / 2 -
			(state->args.radius + state->args.thickness);
	}

	struct pool_buffer *buffer = get_next_buffer(state->shm,
			surface->indicator_buffers, buffer_width, buffer_height);
	if (buffer == NULL) {
		return;
	}

	// Render the buffer
	cairo_t *cairo = buffer->cairo;
	cairo_set_antialias(cairo, CAIRO_ANTIALIAS_BEST);

	cairo_identity_matrix(cairo);

	// Clear
	cairo_save(cairo);
	cairo_set_source_rgba(cairo, 0, 0, 0, 0);
	cairo_set_operator(cairo, CAIRO_OPERATOR_SOURCE);
	cairo_paint(cairo);
	cairo_restore(cairo);

	float type_indicator_border_thickness =
		TYPE_INDICATOR_BORDER_THICKNESS * surface->scale;

	if (draw_indicator) {
		// Fill inner circle
		cairo_set_line_width(cairo, 0);
		cairo_arc(cairo, buffer_width / 2, buffer_diameter / 2,
				arc_radius - arc_thickness / 2, 0, 2 * M_PI);
		set_color_for_state(cairo, state, &state->args.colors.inside);
		cairo_fill_preserve(cairo);
		cairo_stroke(cairo);

		// Draw ring
		cairo_set_line_width(cairo, arc_thickness);
		cairo_arc(cairo, buffer_width / 2, buffer_diameter / 2, arc_radius,
				0, 2 * M_PI);
		set_color_for_state(cairo, state, &state->args.colors.ring);
		cairo_stroke(cairo);

		// Draw a message
		configure_font_drawing(cairo, state, surface->subpixel, arc_radius);
		set_color_for_state(cairo, state, &state->args.colors.text);

		if (text) {
			cairo_text_extents_t extents;
			cairo_font_extents_t fe;
			double x, y;
			cairo_text_extents(cairo, text, &extents);
			cairo_font_extents(cairo, &fe);
			x = (buffer_width / 2) -
				(extents.width / 2 + extents.x_bearing);
			y = text_top + fe.ascent;

			cairo_move_to(cairo, x, y);
			cairo_show_text(cairo, text);
			cairo_close_path(cairo);
			cairo_new_sub_path(cairo);
		}

		// Typing indicator: Highlight random part on keypress
		if (state->input_state == INPUT_STATE_LETTER ||
				state->input_state == INPUT_STATE_BACKSPACE) {
			double highlight_start = state->highlight_start * (M_PI / 1024.0);
			cairo_arc(cairo, buffer_width / 2, buffer_diameter / 2,
					arc_radius, highlight_start,
					highlight_start + TYPE_INDICATOR_RANGE);
			if (state->input_state == INPUT_STATE_LETTER) {
				if (state->xkb.caps_lock && state->args.show_caps_lock_indicator) {
					cairo_set_source_u32(cairo, state->args.colors.caps_lock_key_highlight);
				} else {
					cairo_set_source_u32(cairo, state->args.colors.key_highlight);
				}
			} else {
				if (state->xkb.caps_lock && state->args.show_caps_lock_indicator) {
					cairo_set_source_u32(cairo, state->args.colors.caps_lock_bs_highlight);
				} else {
					cairo_set_source_u32(cairo, state->args.colors.bs_highlight);
				}
			}
			cairo_stroke(cairo);

			// Draw borders
			cairo_set_source_u32(cairo, state->args.colors.separator);
			cairo_arc(cairo, buffer_width / 2, buffer_diameter / 2,
					arc_radius, highlight_start,
					highlight_start + type_indicator_border_thickness);
			cairo_stroke(cairo);

			cairo_arc(cairo, buffer_width / 2, buffer_diameter / 2,
					arc_radius, highlight_start + TYPE_INDICATOR_RANGE,
					highlight_start + TYPE_INDICATOR_RANGE +
						type_indicator_border_thickness);
			cairo_stroke(cairo);
		}

		// Draw inner + outer border of the circle
		set_color_for_state(cairo, state, &state->args.colors.line);
		cairo_set_line_width(cairo, 2.0 * surface->scale);
		cairo_arc(cairo, buffer_width / 2, buffer_diameter / 2,
				arc_radius - arc_thickness / 2, 0, 2 * M_PI);
		cairo_stroke(cairo);
		cairo_arc(cairo, buffer_width / 2, buffer_diameter / 2,
				arc_radius + arc_thickness / 2, 0, 2 * M_PI);
		cairo_stroke(cairo);

		// display layout text separately
		if (layout_text) {
			cairo_text_extents_t extents;
			cairo_font_extents_t fe;
			double x, y;
			double box_padding = 4.0 * surface->scale;
			cairo_text_extents(cairo, layout_text, &extents);
			cairo_font_extents(cairo, &fe);
			// upper left coordinates for box
			x = (buffer_width / 2) - (extents.width / 2) - box_padding;
			y = layout_top;

			// background box
			cairo_rectangle(cairo, x, y,
				extents.width + 2.0 * box_padding,
				fe.height + 2.0 * box_padding);
			cairo_set_source_u32(cairo, state->args.colors.layout_background);
			cairo_fill_preserve(cairo);
			// border
			cairo_set_source_u32(cairo, state->args.colors.layout_border);
			cairo_stroke(cairo);

			// take font extents and padding into account
			cairo_move_to(cairo,
				x - extents.x_bearing + box_padding,
				y + (fe.height - fe.descent) + box_padding);
			cairo_set_source_u32(cairo, state->args.colors.layout_text);
			cairo_show_text(cairo, layout_text);
			cairo_new_sub_path(cairo);
		}
	}

	commit_indicator(surface, buffer, subsurf_xpos, subsurf_ypos);
}
