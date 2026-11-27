#ifndef _SWAY_XDG_SESSION_MANAGEMENT_V1_H
#define _SWAY_XDG_SESSION_MANAGEMENT_V1_H
#include <stdbool.h>
#include <wayland-server-core.h>

struct sway_view;

/**
 * Loads the sessions saved by an earlier run of sway, from
 * $XDG_STATE_HOME/sway/xdg-sessions.json.
 */
bool xdg_session_manager_v1_create(struct wl_display *display);

/**
 * Remembers where the windows still shown are and saves the sessions. Runs on
 * exit before the clients go away.
 */
void xdg_session_manager_v1_finish(void);

/**
 * Puts a view that is being mapped for the first time after
 * xdg_session_v1.restore_toplevel where its toplevel was when it left.
 * Returns false, leaving the view alone, when there is nothing to restore or
 * none of the remembered places exists any more.
 */
bool xdg_session_place_view(struct sway_view *view);

/**
 * Makes a view placed by xdg_session_place_view floating again if it was
 * floating, at its old position and size. Runs after view_map has decided on
 * tiling or floating for new views.
 */
void xdg_session_restore_floating(struct sway_view *view);

/**
 * Remembers where the view is. Must run while the view is still in the tree.
 */
void xdg_session_handle_unmap(struct sway_view *view);

#endif
