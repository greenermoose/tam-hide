/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "controller.h"
#include "desktop_lock.h"
#include "idle_watch.h"
#include "session_sync.h"
#include "sleep_watch.h"
#include "vt_prompt.h"

#include <tam.h>
/* Built and tested against libtam 0.20.7 (libtam work/W36). */
#if TAM_VERSION_MAJOR == 0 && (TAM_VERSION_MINOR < 20 || \
    (TAM_VERSION_MINOR == 20 && TAM_VERSION_PATCH < 7))
#error "tam-hide needs libtam 0.20.7 or later"
#endif

#include <errno.h>
#include <grp.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <unistd.h>

#ifndef TAM_HIDE_VERSION
#define TAM_HIDE_VERSION "0.4.0"
#endif

#define SLEEP_LOCK_BUDGET_MS 3500
#define MAX_IDLE_LOCK_SEC 86400

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_reload = 0;

static void on_signal(int sig) {
	if (sig == SIGHUP)
		g_reload = 1;
	else
		g_stop = 1;
}

static int clamp_timeout(int cur, int candidate) {
	if (candidate < 0)
		return cur;
	if (cur < 0 || candidate < cur)
		return candidate;
	return cur;
}

static void usage(const char *prog) {
	fprintf(stderr,
			"Usage: %s [--lock-vt N] [--socket PATH] [--auth-socket PATH]\n"
			"          [--auth-group GROUP] [--auth-mode OCTAL] [--store PATH]\n"
			"          [--tty-dev PATH] [--idle-lock SECONDS] [--input-dir PATH]\n"
			"          [--no-logind] [--no-sleep-lock] [--no-vt-prompt]\n"
			"          [--release-on-exit]\n"
			"tam-hided %s — whole-seat VT controller.\n",
			prog, TAM_HIDE_VERSION);
}

int main(int argc, char **argv) {
	int lock_vt = 7;
	const char *socket_path = "/run/tam-hide/control.sock";
	const char *auth_socket_path = NULL;
	const char *auth_group = NULL;
	mode_t auth_mode = 0;
	bool auth_mode_set = false;
	const char *store_path = TAM_HIDE_DEFAULT_STORE_PATH;
	const char *tty_dev = "/dev/tty0";
	const char *input_dir = "/dev/input";
	uint64_t idle_lock_sec = 0;
	bool use_logind = true;
	bool use_sleep_lock = true;
	bool use_vt_prompt = true;
	bool release_on_exit = false;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--lock-vt") == 0 && i + 1 < argc) {
			int64_t vt = 0;
			const char *a = argv[++i];
			if (tam_parse_i64(a, strlen(a), 10, 0, &vt) != 0 || vt < 1 || vt > 63) {
				fprintf(stderr, "tam-hided: invalid --lock-vt\n");
				return 2;
			}
			lock_vt = (int)vt;
		} else if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
			socket_path = argv[++i];
		} else if (strcmp(argv[i], "--auth-socket") == 0 && i + 1 < argc) {
			auth_socket_path = argv[++i];
		} else if (strcmp(argv[i], "--auth-group") == 0 && i + 1 < argc) {
			auth_group = argv[++i];
		} else if (strcmp(argv[i], "--auth-mode") == 0 && i + 1 < argc) {
			uint64_t m = 0;
			const char *a = argv[++i];
			if (tam_parse_u64(a, strlen(a), 8, 0, &m) != 0 || m > 0777) {
				fprintf(stderr, "tam-hided: invalid --auth-mode\n");
				return 2;
			}
			auth_mode = (mode_t)m;
			auth_mode_set = true;
		} else if (strcmp(argv[i], "--store") == 0 && i + 1 < argc) {
			store_path = argv[++i];
		} else if (strcmp(argv[i], "--tty-dev") == 0 && i + 1 < argc) {
			tty_dev = argv[++i];
		} else if (strcmp(argv[i], "--idle-lock") == 0 && i + 1 < argc) {
			uint64_t sec = 0;
			const char *a = argv[++i];
			if (tam_parse_u64(a, strlen(a), 10, 0, &sec) != 0 ||
				sec > MAX_IDLE_LOCK_SEC) {
				fprintf(stderr, "tam-hided: invalid --idle-lock\n");
				return 2;
			}
			idle_lock_sec = sec;
		} else if (strcmp(argv[i], "--input-dir") == 0 && i + 1 < argc) {
			input_dir = argv[++i];
		} else if (strcmp(argv[i], "--no-logind") == 0) {
			use_logind = false;
		} else if (strcmp(argv[i], "--no-sleep-lock") == 0) {
			use_sleep_lock = false;
		} else if (strcmp(argv[i], "--no-vt-prompt") == 0) {
			use_vt_prompt = false;
		} else if (strcmp(argv[i], "--release-on-exit") == 0) {
			release_on_exit = true;
		} else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
			usage(argv[0]);
			return 0;
		} else {
			usage(argv[0]);
			return 2;
		}
	}

	(void)prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);

	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);

	struct linux_vt_ctx vctx;
	struct vt_ops vops;
	vt_linux_init(&vops, &vctx, tty_dev);

	struct session_watcher watcher;
	memset(&watcher, 0, sizeof(watcher));
	watcher.fd = watcher.folder_fd = watcher.mounts_fd = -1;
	if (use_logind) {
		int wrc = session_watcher_init(&watcher);
		if (wrc < 0 && wrc != -ENOTSUP)
			fprintf(stderr, "tam-hided: logind watcher unavailable: %s\n",
					strerror(-wrc));
	}

	/* Without a way to know who is logged in, start with the seat locked. */
	struct seat_controller ctrl;
	int rc = (watcher.active ? controller_init_open : controller_init)(
		&ctrl, &vops, lock_vt, socket_path, 0);
	if (rc < 0) {
		fprintf(stderr, "tam-hided: init failed: %s\n", strerror(-rc));
		return 1;
	}
	if (watcher.active)
		(void)session_watcher_sync(&watcher, &ctrl);
	ctrl.starting = false;

	int lrc = controller_load_store(&ctrl, store_path);
	if (lrc < 0 && lrc != -ENOENT) {
		fprintf(stderr, "tam-hided: failed to load passcode store %s: %s\n",
				store_path, strerror(-lrc));
		controller_cleanup(&ctrl, release_on_exit);
		return 1;
	}

	if (auth_socket_path) {
		gid_t gid = (gid_t)-1;
		if (auth_group) {
			struct group *gr = getgrnam(auth_group);
			if (!gr) {
				fprintf(stderr, "tam-hided: unknown group %s\n", auth_group);
				controller_cleanup(&ctrl, release_on_exit);
				return 1;
			}
			gid = gr->gr_gid;
		}
		if (!auth_mode_set)
			auth_mode = auth_group ? 0660 : 0666;

		rc = controller_enable_auth_socket(&ctrl, auth_socket_path, auth_mode,
										   gid);
		if (rc < 0) {
			fprintf(stderr, "tam-hided: auth socket failed: %s\n",
					strerror(-rc));
			controller_cleanup(&ctrl, release_on_exit);
			return 1;
		}
	}

	struct vt_prompt prompt;
	memset(&prompt, 0, sizeof(prompt));
	prompt.fd = -1;
	if (use_vt_prompt) {
		int prc = vt_prompt_init_vt(&prompt, lock_vt);
		if (prc < 0) {
			fprintf(stderr, "tam-hided: tty%d prompt unavailable: %s\n",
					lock_vt, strerror(-prc));
		}
	}

	int64_t now_ms = tam_monotonic_ms();
	struct idle_watch idle;
	memset(&idle, 0, sizeof(idle));
	idle.inotify_fd = -1;
	if (idle_lock_sec > 0) {
		int irc = idle_watch_init(&idle, input_dir, idle_lock_sec * 1000ULL,
								  now_ms);
		if (irc < 0)
			fprintf(stderr, "tam-hided: idle watch unavailable: %s\n",
					strerror(-irc));
	}

	struct sleep_watch sleepw;
	memset(&sleepw, 0, sizeof(sleepw));
	sleepw.inhibitor_fd = -1;
	if (use_logind && use_sleep_lock) {
		int src = sleep_watch_init(&sleepw, now_ms);
		if (src < 0 && src != -ENOTSUP)
			fprintf(stderr, "tam-hided: sleep watch unavailable: %s\n",
					strerror(-src));
	}

	fprintf(stderr,
			"tam-hided %s: ready on lock_vt=%d state=%s socket=%s%s%s%s%s"
			" idle_lock=%lus sleep_lock=%s\n",
			TAM_HIDE_VERSION, lock_vt, seat_state_name(ctrl.state), socket_path,
			auth_socket_path ? " auth_socket=" : "",
			auth_socket_path ? auth_socket_path : "",
			!watcher.active ? "" :
			session_watcher_found(&watcher) ? " logind=on" : " logind=waiting",
			prompt.active ? " vt_prompt=on" : "",
			(unsigned long)idle_lock_sec,
			sleepw.active ? "on" : "off");
	fflush(stderr);

	bool sleep_lock_pending = false;
	int64_t sleep_lock_deadline_ms = 0;

	while (!g_stop) {
		if (g_reload) {
			g_reload = 0;
			int rrc = controller_reload_store(&ctrl);
			if (rrc < 0) {
				fprintf(stderr, "tam-hided: store reload failed: %s\n",
						strerror(-rrc));
			} else {
				fprintf(stderr, "tam-hided: store reloaded (%zu accounts)\n",
						ctrl.store.count);
			}
			fflush(stderr);
		}

		now_ms = tam_monotonic_ms();

		/* Check idle timeout only while a user is active and unlocked. */
		int poll_timeout_ms = -1;
		bool idle_armed = (idle.active && ctrl.state == SEAT_STATE_ACTIVE_USER &&
						   !controller_active_is_locked_desktop(&ctrl));
		if (idle_armed) {
			bool idle_expired = false;
			int idle_ms = idle_watch_next_timeout_ms(&idle, now_ms, &idle_expired);
			if (idle_expired) {
				const struct seat_session *s = controller_active_session(&ctrl);
				if (s && idle_watch_stay_awake(s->uid)) {
					idle_watch_reset(&idle, now_ms);
				} else {
					uid_t d_uid = 0;
					int d_vt = 0;
					if (controller_active_needs_desktop_lock(&ctrl, &d_uid, &d_vt)) {
						int drc = desktop_lock_request(d_uid);
						if (drc < 0 && drc != -ENOENT) {
							fprintf(stderr,
									"tam-hided: idle desktop lock failed (uid=%u vt=%d): %s\n",
									(unsigned)d_uid, d_vt, strerror(-drc));
							fflush(stderr);
						}
						idle_watch_reset(&idle, now_ms);
					} else {
						int lck = controller_lock_seat_now(&ctrl, "idle lock", false);
						if (lck == 0 && prompt.active)
							vt_prompt_reset(&prompt, NULL);
						idle_watch_reset(&idle, now_ms);
					}
				}
				idle_armed = (idle.active && ctrl.state == SEAT_STATE_ACTIVE_USER &&
							  !controller_active_is_locked_desktop(&ctrl));
				if (idle_armed)
					idle_ms = idle_watch_next_timeout_ms(&idle, now_ms, NULL);
			}
			if (idle_armed)
				poll_timeout_ms = clamp_timeout(poll_timeout_ms, idle_ms);
		}

		/* Check pending sleep lock completion or deadline. */
		if (sleep_lock_pending) {
			if (ctrl.state == SEAT_STATE_OPEN ||
				ctrl.state == SEAT_STATE_LOCKED ||
				controller_active_is_locked_desktop(&ctrl)) {
				sleep_lock_pending = false;
				sleep_watch_release_inhibitor(&sleepw);
			} else if (now_ms >= sleep_lock_deadline_ms) {
				fprintf(stderr,
						"tam-hided: desktop did not confirm lock before sleep; "
						"locking seat to VT %d\n",
						lock_vt);
				fflush(stderr);
				if (controller_lock_seat_now(&ctrl, "sleep lock", true) == 0 &&
					prompt.active)
					vt_prompt_reset(&prompt, NULL);
				sleep_lock_pending = false;
				sleep_watch_release_inhibitor(&sleepw);
			} else {
				int64_t rem = sleep_lock_deadline_ms - now_ms;
				poll_timeout_ms = clamp_timeout(
					poll_timeout_ms, rem > INT_MAX ? INT_MAX : (int)rem);
			}
		}

		/* Prompt only needs a timer when a half-typed passcode or picker is up. */
		if (prompt.active && ctrl.state == SEAT_STATE_LOCKED &&
			(prompt.pass_len > 0 || prompt.mode == VT_PROMPT_PICKER)) {
			int64_t elapsed = now_ms - prompt.last_input_ms;
			int64_t rem = TAM_HIDE_VT_PROMPT_IDLE_CLEAR_MS - elapsed;
			int p_ms = (rem < 50) ? 50 : (rem > 1000 ? 1000 : (int)rem);
			poll_timeout_ms = clamp_timeout(poll_timeout_ms, p_ms);
		}

		struct pollfd pfds[6 + TAM_HIDE_MAX_INPUT_DEVS];
		nfds_t nfds = 0;
		int idx_ctrl = -1, idx_auth = -1, idx_watch = -1, idx_prompt = -1;
		size_t idx_idle_start = 0, idle_fd_count = 0;

		idx_ctrl = (int)nfds;
		pfds[nfds].fd = ctrl.listen_fd;
		pfds[nfds].events = POLLIN;
		pfds[nfds].revents = 0;
		nfds++;

		if (ctrl.auth_fd >= 0) {
			idx_auth = (int)nfds;
			pfds[nfds].fd = ctrl.auth_fd;
			pfds[nfds].events = POLLIN;
			pfds[nfds].revents = 0;
			nfds++;
		}

		int wfd = session_watcher_fd(&watcher);
		if (wfd >= 0) {
			idx_watch = (int)nfds;
			pfds[nfds].fd = wfd;
			pfds[nfds].events = POLLIN;
			pfds[nfds].revents = 0;
			nfds++;
		}

		int pfd = vt_prompt_fd(&prompt);
		if (pfd >= 0 && ctrl.state == SEAT_STATE_LOCKED &&
			ctrl.active_vt == ctrl.lock_vt) {
			idx_prompt = (int)nfds;
			pfds[nfds].fd = pfd;
			pfds[nfds].events = POLLIN;
			pfds[nfds].revents = 0;
			nfds++;
		}

		if (sleepw.active) {
			int sfd = -1;
			short sev = 0;
			int sto = -1;
			if (sleep_watch_get_poll(&sleepw, now_ms, &sfd, &sev, &sto) &&
				sfd >= 0) {
				pfds[nfds].fd = sfd;
				pfds[nfds].events = sev;
				pfds[nfds].revents = 0;
				nfds++;
			}
			poll_timeout_ms = clamp_timeout(poll_timeout_ms, sto);
		}

		if (idle_armed) {
			idx_idle_start = (size_t)nfds;
			size_t avail = (sizeof(pfds) / sizeof(pfds[0])) - (size_t)nfds;
			idle_fd_count = idle_watch_collect_fds(&idle, now_ms, &pfds[nfds],
												   avail);
			nfds += (nfds_t)idle_fd_count;
		}

		enum seat_state prev_state = ctrl.state;
		bool prev_desktop_locked = controller_active_is_locked_desktop(&ctrl);
		int prc = poll(pfds, nfds, poll_timeout_ms);
		if (prc < 0) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "tam-hided: poll failed: %s\n", strerror(errno));
			break;
		}

		now_ms = tam_monotonic_ms();

		if (prc > 0) {
			if (idx_ctrl >= 0 && (pfds[idx_ctrl].revents & POLLIN))
				(void)controller_handle_one(&ctrl);
			if (idx_auth >= 0 && (pfds[idx_auth].revents & POLLIN))
				(void)controller_handle_auth_one(&ctrl);
			if (idx_watch >= 0) {
				if (pfds[idx_watch].revents & (POLLHUP | POLLERR | POLLNVAL)) {
					fprintf(stderr, "tam-hided: logind watcher hung up; disabling\n");
					fflush(stderr);
					session_watcher_destroy(&watcher);
				} else if (pfds[idx_watch].revents & POLLIN) {
					bool found = session_watcher_found(&watcher);
					(void)session_watcher_sync(&watcher, &ctrl);
					if (session_watcher_found(&watcher) != found) {
						fprintf(stderr, "tam-hided: login manager %s\n",
								found ? "gone; waiting for it" : "found");
						fflush(stderr);
					}
				}
			}
			if (idx_prompt >= 0) {
				if (pfds[idx_prompt].revents & (POLLHUP | POLLERR | POLLNVAL)) {
					vt_prompt_destroy(&prompt);
					if (vt_prompt_init_vt(&prompt, lock_vt) < 0) {
						fprintf(stderr,
								"tam-hided: tty%d prompt hung up; disabling\n",
								lock_vt);
						fflush(stderr);
					}
				} else if ((pfds[idx_prompt].revents & POLLIN) &&
						   ctrl.state == SEAT_STATE_LOCKED) {
					(void)vt_prompt_handle_input(&prompt, &ctrl);
				}
			}
			if (idle_fd_count > 0) {
				idle_watch_handle_events(&idle, &pfds[idx_idle_start],
										 idle_fd_count, now_ms);
			}
		}

		/* Always process sleep_watch (handles bus queue, retries, and signals). */
		if (sleepw.active) {
			bool prepare_sleep = false;
			sleep_watch_process(&sleepw, now_ms, &prepare_sleep);
			if (prepare_sleep && !sleep_lock_pending) {
				if (ctrl.state == SEAT_STATE_OPEN ||
					ctrl.state == SEAT_STATE_LOCKED ||
					controller_active_is_locked_desktop(&ctrl)) {
					sleep_watch_release_inhibitor(&sleepw);
				} else {
					uid_t d_uid = 0;
					int d_vt = 0;
					if (controller_active_needs_desktop_lock(&ctrl, &d_uid, &d_vt)) {
						int drc = desktop_lock_request(d_uid);
						if (drc == 0) {
							sleep_lock_pending = true;
							sleep_lock_deadline_ms = now_ms + SLEEP_LOCK_BUDGET_MS;
						} else {
							/* No reachable tam-pane: fail closed to lock_vt. */
							if (controller_lock_seat_now(&ctrl, "sleep lock", true) == 0 &&
								prompt.active)
								vt_prompt_reset(&prompt, NULL);
							sleep_watch_release_inhibitor(&sleepw);
						}
					} else {
						if (controller_lock_seat_now(&ctrl, "sleep lock", false) == 0 &&
							prompt.active)
							vt_prompt_reset(&prompt, NULL);
						sleep_watch_release_inhibitor(&sleepw);
					}
				}
			}
		}

		/* Reset idle timer whenever the user enters an active unlocked session. */
		bool now_desktop_locked = controller_active_is_locked_desktop(&ctrl);
		if (idle.active && ctrl.state == SEAT_STATE_ACTIVE_USER &&
			!now_desktop_locked &&
			(prev_state != SEAT_STATE_ACTIVE_USER || prev_desktop_locked)) {
			idle_watch_reset(&idle, now_ms);
		}

		if (prompt.active) {
			if (prev_state != SEAT_STATE_LOCKED &&
				ctrl.state == SEAT_STATE_LOCKED) {
				vt_prompt_reset(&prompt, NULL);
			} else if (ctrl.state == SEAT_STATE_LOCKED) {
				vt_prompt_tick(&prompt, now_ms);
			}
		}
	}

	sleep_watch_destroy(&sleepw);
	idle_watch_destroy(&idle);
	vt_prompt_destroy(&prompt);
	session_watcher_destroy(&watcher);
	controller_cleanup(&ctrl, release_on_exit);
	return 0;
}
