/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "tui_lock.h"
#include "lock_state.h"

#include <signal.h>
#include <stdio.h>
#include <string.h>

#include <tam_tty.h>
#include <tam_tui.h>
#include <tam_uni.h>

#define FIELD_COLS 34
#define ESC_MS 50

struct tui_lock {
	tam_tty_t tty;
	tam_tui_t *ui;
	tam_key_parser_t keys;
	struct lock_state state;
	struct auth_job auth;
	auth_verify_fn verify;
	void *ctx;
};

static void centered(tam_tui_t *ui, tam_tui_rect_t s, int row, const char *text,
					 int role) {
	int len = (int)strlen(text);
	int col = len < s.cols ? (s.cols - len) / 2 : 0;
	if (row >= 0 && row < s.rows)
		(void)tam_tui_put(ui, s, row, col, text, TAM_TUI_NUL, role);
}

static void draw(struct tui_lock *l) {
	const struct lock_state *st = &l->state;
	int64_t now = lock_monotonic_ms();
	char status[96];
	lock_state_status_text(st, now, status, sizeof(status));
	bool bad = st->ui_state == LOCK_UI_FAILED || st->ui_state == LOCK_UI_LOCKOUT;

	/* One mark a character, as many as fit. */
	char field[FIELD_COLS + 1];
	size_t room = FIELD_COLS - 4;
	size_t marks = st->char_count < room ? st->char_count : room;
	memset(field, ' ', FIELD_COLS);
	field[FIELD_COLS] = '\0';
	field[0] = '[';
	field[FIELD_COLS - 1] = ']';
	memset(field + 2 + (room - marks) / 2, '*', marks);

	tam_tui_frame_begin(l->ui);
	tam_tui_rect_t s = tam_tui_screen(l->ui);
	tam_tui_fill(l->ui, s, TAM_TUI_ROLE_TEXT);
	int top = s.rows / 2 - 3;
	if (top < 0)
		top = 0;
	centered(l->ui, s, top, "Locked", TAM_TUI_ROLE_TITLE);
	centered(l->ui, s, top + 2, field,
			 bad ? TAM_TUI_ROLE_ERROR : TAM_TUI_ROLE_ACCENT);
	centered(l->ui, s, top + 4, status[0] ? status
			 : "Type your login password and press Enter",
			 bad ? TAM_TUI_ROLE_ERROR : TAM_TUI_ROLE_DIM);
	for (int i = 0; st->guide && i < LOCK_GUIDE_COUNT; i++)
		centered(l->ui, s, top + 6 + i, lock_guide_lines[i], TAM_TUI_ROLE_DIM);
	(void)tam_tui_frame_end(l->ui);
}

/* Returns true when there is something new to draw. */
static bool on_key(struct tui_lock *l, const tam_key_event_t *ev) {
	int64_t now = lock_monotonic_ms();
	switch (ev->type) {
	case TAM_KEY_ENTER: {
		if (!lock_state_can_submit(&l->state, now))
			return false;
		char pass[TAM_HIDE_MAX_PASS_BYTES + 1];
		size_t len = 0;
		if (lock_state_begin_verify(&l->state, pass, sizeof(pass), &len) &&
			auth_start(&l->auth, l->verify, l->ctx, pass, len) < 0)
			lock_state_on_auth_result(&l->state, false, now);
		explicit_bzero(pass, sizeof(pass));
		return true;
	}
	case TAM_KEY_BACKSPACE:
		return lock_state_backspace(&l->state, now);
	case TAM_KEY_ESC:
		if (l->state.guide) {
			l->state.guide = false;
			return true;
		}
		return lock_state_clear(&l->state, now);
	case TAM_KEY_CHAR: {
		if ((ev->mods & TAM_MOD_CTRL) != 0 &&
			(ev->codepoint == 'g' || ev->codepoint == 'G')) {
			l->state.guide = !l->state.guide;
			return true;
		}
		if ((ev->mods & TAM_MOD_CTRL) != 0)
			return (ev->codepoint == 'u' || ev->codepoint == 'U') &&
				lock_state_clear(&l->state, now);
		if ((ev->mods & TAM_MOD_ALT) != 0)
			return false;
		char utf8[4];
		size_t n = tam_utf8_encode(ev->codepoint, utf8);
		bool changed = n > 0 &&
			lock_state_append_utf8(&l->state, utf8, n, now);
		explicit_bzero(utf8, sizeof(utf8));
		return changed;
	}
	default:
		return false;
	}
}

static bool take_keys(struct tui_lock *l) {
	bool changed = false;
	tam_key_event_t ev;
	while (tam_key_next(&l->keys, &ev) == 1)
		changed |= on_key(l, &ev);
	return changed;
}

/* How long nothing can happen by itself; -1: until a key. */
static int wait_ms(const struct tui_lock *l) {
	if (tam_key_pending(&l->keys) > 0)
		return ESC_MS;
	if (l->state.ui_state != LOCK_UI_FAILED &&
		l->state.ui_state != LOCK_UI_LOCKOUT)
		return -1;
	int64_t left = l->state.state_until_ms - lock_monotonic_ms();
	if (left < 1)
		return 1;
	/* A lockout counts its seconds down. */
	return left > 1000 ? (int)(left % 1000) + 1 : (int)left;
}

/* Returns 0 unlocked, 1 when the terminal is gone. */
static int loop(struct tui_lock *l) {
	for (;;) {
		draw(l);
		bool changed = false;
		while (!changed) {
			tam_tty_watch_fd(&l->tty, l->auth.result_fd);
			char buf[64];
			int n = tam_tty_read(&l->tty, buf, sizeof(buf), wait_ms(l));
			if (n == TAM_TTY_EOF || n == -1)
				return 1;
			if (n == TAM_TTY_WOKEN) {
				enum auth_outcome out = auth_finish(&l->auth);
				if (out == AUTH_OK)
					return 0;
				lock_state_on_auth_result(&l->state, false, lock_monotonic_ms());
				changed = true;
			} else if (n == TAM_TTY_RESIZED) {
				(void)tam_tui_resize(l->ui, l->tty.rows, l->tty.cols);
				changed = true;
			} else if (n == 0) {
				tam_key_event_t ev;
				if (tam_key_pending(&l->keys) > 0 &&
					tam_key_timeout(&l->keys, &ev) == 1)
					changed |= on_key(l, &ev);
				changed |= take_keys(l);
			}
			for (int at = 0; n > 0 && at < n;) {
				int took = tam_key_feed(&l->keys, buf + at, (size_t)(n - at));
				if (took < 0)
					break;
				at += took;
				changed |= take_keys(l);
			}
			explicit_bzero(buf, sizeof(buf));
			changed |= lock_state_tick(&l->state, lock_monotonic_ms());
		}
	}
}

int tui_lock_run(int in_fd, int out_fd, auth_verify_fn verify, void *ctx) {
	struct tui_lock l = {.verify = verify, .ctx = ctx};
	if (tam_tty_open(&l.tty, in_fd, out_fd) < 0 || !l.tty.interactive) {
		fprintf(stderr, "tam-hide: --tui needs a terminal\n");
		return 2;
	}
	signal(SIGINT, SIG_IGN);
	signal(SIGQUIT, SIG_IGN);
	signal(SIGTSTP, SIG_IGN);
	tam_tui_options_t options = {.tty = &l.tty, .no_mouse = true};
	l.ui = tam_tui_open(&options);
	if (!l.ui) {
		fprintf(stderr, "tam-hide: cannot draw in this terminal\n");
		tam_tty_close(&l.tty);
		return 1;
	}
	(void)tam_tty_watch_resize(&l.tty);
	tam_key_init(&l.keys);
	lock_state_init(&l.state);
	auth_job_init(&l.auth);
	int status = loop(&l);
	auth_cancel(&l.auth);
	lock_state_destroy(&l.state);
	explicit_bzero(&l.keys, sizeof(l.keys));
	tam_tui_close(l.ui);
	return status;
}
