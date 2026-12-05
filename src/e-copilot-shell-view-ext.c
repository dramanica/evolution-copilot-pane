#include "config.h"
#include "e-copilot-shell-view-ext.h"
#include "e-copilot-pane.h"
#include "e-copilot-resolver.h"

#include <shell/e-shell.h>
#include <shell/e-shell-window.h>
#include <shell/e-shell-view.h>
#include <shell/e-shell-content.h>
#include <mail/e-mail-reader.h>
#include <e-util/e-util.h>
#include <string.h>

#define DEFAULT_PANE_WIDTH 460
#define AUTO_FOLLOW_DEBOUNCE_MS 350

struct _ECopilotShellViewExt {
	EExtension parent_instance;

	gboolean ui_initialized;
	gboolean pane_attached;

	GtkWidget *paned;
	ECopilotPane *copilot_pane;
	EMailReader *mail_reader;
	ECopilotResolver *resolver;
	EUIAction *toggle_action;
	EUIAction *todo_btn_action;

	CamelFolder *current_folder;
	gchar *current_uid;
	gchar *current_subject;
	gchar *loaded_uid;

	GCancellable *resolve_cancellable;
	guint debounce_id;
	guint prewarm_id;
	gint saved_pane_width;
	gboolean syncing_action;
	gboolean syncing_todo_action;
	gboolean restore_todo_on_close;
	gboolean pending_startup_todo_restore;
};

G_DEFINE_DYNAMIC_TYPE (ECopilotShellViewExt, e_copilot_shell_view_ext, E_TYPE_EXTENSION)

static gchar *
state_file_path (void)
{
	return g_build_filename (g_get_user_config_dir (), "evolution", "copilot-pane", "state.ini", NULL);
}

static void
load_saved_state (ECopilotShellViewExt *self)
{
	gchar *path = state_file_path ();
	GKeyFile *kf = g_key_file_new ();

	self->saved_pane_width = DEFAULT_PANE_WIDTH;
	if (g_key_file_load_from_file (kf, path, G_KEY_FILE_NONE, NULL)) {
		GError *err = NULL;
		gint w = g_key_file_get_integer (kf, "pane", "width", &err);
		if (!err && w >= 340 && w <= 1200)
			self->saved_pane_width = w;
		g_clear_error (&err);

		gboolean af = g_key_file_get_boolean (kf, "pane", "auto_follow", &err);
		if (!err && self->copilot_pane)
			e_copilot_pane_set_auto_follow (self->copilot_pane, af);
		g_clear_error (&err);

		gboolean restore_todo = g_key_file_get_boolean (kf, "pane", "restore_todo_on_close", &err);
		if (!err && restore_todo)
			self->pending_startup_todo_restore = TRUE;
		g_clear_error (&err);
	}
	g_key_file_unref (kf);
	g_free (path);
}

static void
save_state (ECopilotShellViewExt *self)
{
	gchar *path = state_file_path ();
	gchar *dir = g_path_get_dirname (path);
	GKeyFile *kf = g_key_file_new ();
	gchar *data;

	g_mkdir_with_parents (dir, 0700);
	g_key_file_set_integer (kf, "pane", "width", self->saved_pane_width);
	g_key_file_set_boolean (kf, "pane", "restore_todo_on_close", self->restore_todo_on_close);
	if (self->copilot_pane) {
		g_key_file_set_boolean (kf, "pane", "auto_follow",
		                        e_copilot_pane_get_auto_follow (self->copilot_pane));
	}

	data = g_key_file_to_data (kf, NULL, NULL);
	if (data)
		g_file_set_contents (path, data, -1, NULL);

	g_free (data);
	g_key_file_unref (kf);
	g_free (dir);
	g_free (path);
}

static EMailReader *
find_mail_reader_recursive (GtkWidget *widget)
{
	if (!widget)
		return NULL;
	if (E_IS_MAIL_READER (widget))
		return E_MAIL_READER (widget);

	if (GTK_IS_CONTAINER (widget)) {
		GList *children = gtk_container_get_children (GTK_CONTAINER (widget));
		EMailReader *found = NULL;
		for (GList *l = children; l != NULL && !found; l = l->next) {
			found = find_mail_reader_recursive (GTK_WIDGET (l->data));
		}
		g_list_free (children);
		return found;
	}
	return NULL;
}

static void
update_selection_from_reader (ECopilotShellViewExt *self)
{
	CamelFolder *folder = NULL;
	GPtrArray *uids = NULL;

	if (!self->mail_reader)
		return;

	folder = e_mail_reader_ref_folder (self->mail_reader);
	uids = e_mail_reader_get_selected_uids (self->mail_reader);

	g_clear_object (&self->current_folder);
	g_clear_pointer (&self->current_uid, g_free);
	g_clear_pointer (&self->current_subject, g_free);

	if (folder && uids && uids->len > 0) {
		const gchar *uid = g_ptr_array_index (uids, 0);
		if (uid && *uid) {
			CamelMessageInfo *info = camel_folder_get_message_info (folder, uid);
			self->current_folder = g_object_ref (folder);
			self->current_uid = g_strdup (uid);
			if (info) {
				const gchar *subj = camel_message_info_get_subject (info);
				self->current_subject = g_strdup (subj ? subj : "(No subject)");
				g_object_unref (info);
			}
		}
	}

	if (uids)
		g_ptr_array_unref (uids);
	g_clear_object (&folder);
}

static void
on_resolve_finished (GObject *source_object,
                     GAsyncResult *res,
                     gpointer user_data)
{
	ECopilotResolver *resolver = E_COPILOT_RESOLVER (source_object);
	ECopilotShellViewExt *self = E_COPILOT_SHELL_VIEW_EXT (user_data);
	GError *error = NULL;
	gchar *url;

	url = e_copilot_resolver_resolve_finish (resolver, res, &error);
	if (!url) {
		if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
			e_copilot_pane_set_error (
				self->copilot_pane,
				error ? error->message : "Could not resolve Outlook URL for this email.");
		}
		g_clear_error (&error);
		g_object_unref (self);
		return;
	}

	g_free (self->loaded_uid);
	self->loaded_uid = g_strdup (self->current_uid);
	e_copilot_pane_set_sync_needed (self->copilot_pane, FALSE, NULL);
	e_copilot_pane_load_url (self->copilot_pane, url, self->current_subject);

	g_free (url);
	g_object_unref (self);
}

static void
load_current_message_into_pane (ECopilotShellViewExt *self)
{
	if (!self->copilot_pane || !self->resolver)
		return;

	if (!self->current_folder || !self->current_uid)
		update_selection_from_reader (self);

	if (!self->current_folder || !self->current_uid) {
		e_copilot_pane_set_error (self->copilot_pane, "No email selected.");
		return;
	}

	if (!e_copilot_resolver_is_folder_supported (self->current_folder)) {
		e_copilot_pane_set_error (
			self->copilot_pane,
			"Copilot pane is only available for Exchange (EWS) and Microsoft 365 accounts.");
		return;
	}

	if (self->resolve_cancellable) {
		g_cancellable_cancel (self->resolve_cancellable);
		g_clear_object (&self->resolve_cancellable);
	}
	self->resolve_cancellable = g_cancellable_new ();

	e_copilot_pane_set_loading (self->copilot_pane, "Resolving email in Microsoft 365...");
	e_copilot_resolver_resolve_async (self->resolver,
	                                  self->current_folder,
	                                  self->current_uid,
	                                  self->resolve_cancellable,
	                                  on_resolve_finished,
	                                  g_object_ref (self));
}

static void
set_todo_bar_active (ECopilotShellViewExt *self, gboolean active)
{
	EShellView *shell_view = E_SHELL_VIEW (e_extension_get_extensible (E_EXTENSION (self)));
	EUIManager *ui_manager = shell_view ? e_shell_view_get_ui_manager (shell_view) : NULL;
	EUIAction *todo_action = ui_manager ? e_ui_manager_get_action (ui_manager, "mail-to-do-bar") : NULL;

	if (!todo_action)
		return;

	if (e_ui_action_get_active (todo_action) == active)
		return;

	g_action_change_state (G_ACTION (todo_action), g_variant_new_boolean (active));
	if (e_ui_action_get_active (todo_action) != active)
		e_ui_action_set_active (todo_action, active);
}

static gboolean
is_todo_bar_active (ECopilotShellViewExt *self)
{
	EShellView *shell_view = E_SHELL_VIEW (e_extension_get_extensible (E_EXTENSION (self)));
	EUIManager *ui_manager = shell_view ? e_shell_view_get_ui_manager (shell_view) : NULL;
	EUIAction *todo_action = ui_manager ? e_ui_manager_get_action (ui_manager, "mail-to-do-bar") : NULL;

	return todo_action ? e_ui_action_get_active (todo_action) : FALSE;
}

static void
sync_todo_button_state (ECopilotShellViewExt *self)
{
	if (!self->todo_btn_action || self->syncing_todo_action)
		return;

	self->syncing_todo_action = TRUE;
	e_ui_action_set_active (self->todo_btn_action, is_todo_bar_active (self));
	self->syncing_todo_action = FALSE;
}

static void
on_native_todo_active_notify (GObject *object,
                              GParamSpec *pspec,
                              gpointer user_data)
{
	ECopilotShellViewExt *self = E_COPILOT_SHELL_VIEW_EXT (user_data);
	sync_todo_button_state (self);
}

static void
on_shell_prepare_for_quit (EShell *shell,
                           EActivity *activity,
                           gpointer user_data)
{
	ECopilotShellViewExt *self = E_COPILOT_SHELL_VIEW_EXT (user_data);

	if (self->restore_todo_on_close) {
		self->restore_todo_on_close = FALSE;
		set_todo_bar_active (self, TRUE);
		save_state (self);
	}
}

static void
set_pane_visible (ECopilotShellViewExt *self,
                  gboolean visible,
                  gboolean load_now)
{
	if (!self->pane_attached || !self->copilot_pane)
		return;

	if (visible) {
		gboolean was_visible = gtk_widget_get_visible (GTK_WIDGET (self->copilot_pane));
		if (!was_visible && is_todo_bar_active (self)) {
			self->restore_todo_on_close = TRUE;
			set_todo_bar_active (self, FALSE);
			save_state (self);
		}
		gtk_widget_show (GTK_WIDGET (self->copilot_pane));
		if (!was_visible && self->paned) {
			gint total_w = gtk_widget_get_allocated_width (self->paned);
			gint target_pos = MAX (300, total_w - self->saved_pane_width);
			g_debug ("evolution-copilot-pane: showing pane (total_w=%d, target_pos=%d)", total_w, target_pos);
			if (total_w > 500)
				gtk_paned_set_position (GTK_PANED (self->paned), target_pos);
		}
		if (load_now)
			load_current_message_into_pane (self);
	} else {
		if (self->paned && gtk_widget_get_visible (GTK_WIDGET (self->copilot_pane))) {
			gint pane_w = gtk_widget_get_allocated_width (GTK_WIDGET (self->copilot_pane));
			if (pane_w >= 340 && pane_w <= 1200)
				self->saved_pane_width = pane_w;
		}
		gtk_widget_hide (GTK_WIDGET (self->copilot_pane));
		if (self->restore_todo_on_close) {
			self->restore_todo_on_close = FALSE;
			set_todo_bar_active (self, TRUE);
		}
		save_state (self);
	}

	sync_todo_button_state (self);

	if (self->toggle_action && !self->syncing_action) {
		self->syncing_action = TRUE;
		e_ui_action_set_active (self->toggle_action, visible);
		self->syncing_action = FALSE;
	}
}

static gboolean
on_auto_follow_debounce (gpointer user_data)
{
	ECopilotShellViewExt *self = E_COPILOT_SHELL_VIEW_EXT (user_data);
	self->debounce_id = 0;

	if (self->copilot_pane &&
	    gtk_widget_get_visible (GTK_WIDGET (self->copilot_pane)) &&
	    e_copilot_pane_get_auto_follow (self->copilot_pane)) {
		load_current_message_into_pane (self);
	}
	return G_SOURCE_REMOVE;
}

static void
on_message_loaded (EMailReader *reader,
                   const gchar *message_uid,
                   CamelMimeMessage *message,
                   gpointer user_data)
{
	ECopilotShellViewExt *self = E_COPILOT_SHELL_VIEW_EXT (user_data);
	CamelFolder *folder;
	const gchar *subject = NULL;

	if (!message_uid || !*message_uid)
		return;

	folder = e_mail_reader_ref_folder (reader);
	g_clear_object (&self->current_folder);
	self->current_folder = folder; /* takes ref */

	g_free (self->current_uid);
	self->current_uid = g_strdup (message_uid);

	if (CAMEL_IS_MIME_MESSAGE (message))
		subject = camel_mime_message_get_subject (message);
	g_free (self->current_subject);
	self->current_subject = g_strdup (subject ? subject : "(No subject)");

	if (!self->copilot_pane || !gtk_widget_get_visible (GTK_WIDGET (self->copilot_pane)))
		return;

	if (g_strcmp0 (self->loaded_uid, self->current_uid) == 0)
		return;

	if (e_copilot_pane_get_auto_follow (self->copilot_pane)) {
		if (self->debounce_id)
			g_source_remove (self->debounce_id);
		self->debounce_id = g_timeout_add (AUTO_FOLLOW_DEBOUNCE_MS, on_auto_follow_debounce, self);
	} else {
		e_copilot_pane_set_sync_needed (self->copilot_pane, TRUE, self->current_subject);
	}
}

static void
on_pane_sync_requested (ECopilotPane *pane, gpointer user_data)
{
	ECopilotShellViewExt *self = E_COPILOT_SHELL_VIEW_EXT (user_data);
	update_selection_from_reader (self);
	load_current_message_into_pane (self);
}

static void
on_pane_close_requested (ECopilotPane *pane, gpointer user_data)
{
	ECopilotShellViewExt *self = E_COPILOT_SHELL_VIEW_EXT (user_data);
	set_pane_visible (self, FALSE, FALSE);
}

static void
on_pane_auto_follow_changed (ECopilotPane *pane, gboolean auto_follow, gpointer user_data)
{
	ECopilotShellViewExt *self = E_COPILOT_SHELL_VIEW_EXT (user_data);
	save_state (self);
}

static gboolean
on_prewarm_timeout (gpointer user_data)
{
	ECopilotShellViewExt *self = E_COPILOT_SHELL_VIEW_EXT (user_data);
	self->prewarm_id = 0;

	if (self->copilot_pane && !gtk_widget_get_visible (GTK_WIDGET (self->copilot_pane))) {
		e_copilot_pane_prewarm (self->copilot_pane);
	}
	return G_SOURCE_REMOVE;
}

static void
attach_pane_if_ready (ECopilotShellViewExt *self)
{
	EShellView *shell_view;
	EShellContent *shell_content;
	EShellWindow *shell_window;
	EShell *shell;
	GtkWidget *orig_child;

	if (self->pane_attached)
		return;

	shell_view = E_SHELL_VIEW (e_extension_get_extensible (E_EXTENSION (self)));
	shell_content = e_shell_view_get_shell_content (shell_view);
	if (!shell_content)
		return;

	orig_child = gtk_bin_get_child (GTK_BIN (shell_content));
	if (!orig_child)
		return;

	self->pane_attached = TRUE;

	shell_window = e_shell_view_get_shell_window (shell_view);
	shell = e_shell_window_get_shell (shell_window);
	self->resolver = e_copilot_resolver_new (e_shell_get_registry (shell));

	g_signal_connect_object (shell, "prepare-for-quit",
	                         G_CALLBACK (on_shell_prepare_for_quit), self, 0);

	self->copilot_pane = E_COPILOT_PANE (e_copilot_pane_new ());
	load_saved_state (self);

	/* If Evolution exited/crashed while Copilot had temporarily hidden the To-Do Bar,
	 * restore the To-Do Bar automatically on startup. */
	if (self->pending_startup_todo_restore) {
		self->pending_startup_todo_restore = FALSE;
		self->restore_todo_on_close = FALSE;
		set_todo_bar_active (self, TRUE);
		save_state (self);
	}
	sync_todo_button_state (self);

	g_signal_connect (self->copilot_pane, "sync-requested",
	                  G_CALLBACK (on_pane_sync_requested), self);
	g_signal_connect (self->copilot_pane, "close-requested",
	                  G_CALLBACK (on_pane_close_requested), self);
	g_signal_connect (self->copilot_pane, "auto-follow-changed",
	                  G_CALLBACK (on_pane_auto_follow_changed), self);

	/* Reparent EShellContent's child into a horizontal GtkPaned alongside CopilotPane */
	g_object_ref (orig_child);
	gtk_container_remove (GTK_CONTAINER (shell_content), orig_child);

	self->paned = gtk_paned_new (GTK_ORIENTATION_HORIZONTAL);
	gtk_paned_pack1 (GTK_PANED (self->paned), orig_child, TRUE, FALSE);
	gtk_paned_pack2 (GTK_PANED (self->paned), GTK_WIDGET (self->copilot_pane), FALSE, FALSE);
	gtk_container_add (GTK_CONTAINER (shell_content), self->paned);
	g_object_unref (orig_child);

	gtk_widget_show (self->paned);
	gtk_widget_hide (GTK_WIDGET (self->copilot_pane));

	/* Find EMailReader inside orig_child and listen for selected/loaded emails */
	self->mail_reader = find_mail_reader_recursive (orig_child);
	g_debug ("evolution-copilot-pane: pane attached (mail_reader=%p)", (gpointer) self->mail_reader);
	if (self->mail_reader) {
		g_signal_connect_object (self->mail_reader, "message-loaded",
		                         G_CALLBACK (on_message_loaded), self, 0);
	}

	/* Pre-warm OWA + Copilot quietly 3 seconds after Evolution starts so the
	 * very first Copilot open is fast (~0.5-1s) and immediately grounded. */
	if (!self->prewarm_id)
		self->prewarm_id = g_timeout_add_seconds (3, on_prewarm_timeout, self);
}

static void
on_action_copilot_toggle_state (EUIAction *action,
                                GVariant *state,
                                gpointer user_data)
{
	ECopilotShellViewExt *self = E_COPILOT_SHELL_VIEW_EXT (user_data);
	gboolean active = g_variant_get_boolean (state);

	e_ui_action_set_state (action, state);
	if (self->syncing_action)
		return;

	attach_pane_if_ready (self);
	set_pane_visible (self, active, active);
}

static void
on_action_copilot_toggle_activate (EUIAction *action,
                                   GVariant *parameter,
                                   gpointer user_data)
{
	ECopilotShellViewExt *self = E_COPILOT_SHELL_VIEW_EXT (user_data);
	gboolean next_active = !e_ui_action_get_active (action);

	g_debug ("evolution-copilot-pane: toggle activated -> %d", next_active);
	attach_pane_if_ready (self);
	set_pane_visible (self, next_active, next_active);
}

static void
apply_todo_bar_toggle (ECopilotShellViewExt *self, gboolean next_active)
{
	if (next_active && self->copilot_pane &&
	    gtk_widget_get_visible (GTK_WIDGET (self->copilot_pane))) {
		/* Close Copilot cleanly without double-toggling To-Do Bar */
		self->restore_todo_on_close = FALSE;
		set_pane_visible (self, FALSE, FALSE);
	}
	set_todo_bar_active (self, next_active);
	sync_todo_button_state (self);
}

static void
on_action_todo_toggle_state (EUIAction *action,
                             GVariant *state,
                             gpointer user_data)
{
	ECopilotShellViewExt *self = E_COPILOT_SHELL_VIEW_EXT (user_data);
	gboolean active = g_variant_get_boolean (state);

	e_ui_action_set_state (action, state);
	if (self->syncing_todo_action)
		return;

	apply_todo_bar_toggle (self, active);
}

static void
on_action_todo_toggle_activate (EUIAction *action,
                                GVariant *parameter,
                                gpointer user_data)
{
	ECopilotShellViewExt *self = E_COPILOT_SHELL_VIEW_EXT (user_data);
	gboolean next_active = !is_todo_bar_active (self);

	apply_todo_bar_toggle (self, next_active);
}

static void
on_action_copilot_open_message (EUIAction *action,
                                GVariant *parameter,
                                gpointer user_data)
{
	ECopilotShellViewExt *self = E_COPILOT_SHELL_VIEW_EXT (user_data);

	attach_pane_if_ready (self);
	update_selection_from_reader (self);
	set_pane_visible (self, TRUE, TRUE);
}

static void
setup_ui_if_ready (ECopilotShellViewExt *self, EShellView *shell_view)
{
	EUIManager *ui_manager;

	static const gchar *eui =
		"<eui>"
		"  <headerbar id='main-headerbar'>"
		"    <end>"
		"      <item action='copilot-todo-bar-toggle'/>"
		"      <item action='copilot-pane-toggle'/>"
		"    </end>"
		"  </headerbar>"
		"  <menu id='main-menu'>"
		"    <submenu action='view-menu'>"
		"      <submenu action='layout-menu'>"
		"        <placeholder id='view-layout-custom-menus'>"
		"          <item action='copilot-pane-toggle'/>"
		"        </placeholder>"
		"      </submenu>"
		"    </submenu>"
		"  </menu>"
		"  <toolbar id='main-toolbar-with-headerbar'>"
		"    <placeholder id='mail-toolbar-common'>"
		"      <item action='copilot-todo-bar-toggle'/>"
		"      <item action='copilot-pane-toggle'/>"
		"    </placeholder>"
		"  </toolbar>"
		"  <toolbar id='main-toolbar-without-headerbar'>"
		"    <placeholder id='mail-toolbar-common'>"
		"      <item action='copilot-todo-bar-toggle'/>"
		"      <item action='copilot-pane-toggle'/>"
		"    </placeholder>"
		"  </toolbar>"
		"  <toolbar id='mail-preview-toolbar'>"
		"    <placeholder id='mail-toolbar-common'>"
		"      <item action='copilot-pane-open-message'/>"
		"    </placeholder>"
		"  </toolbar>"
		"  <menu id='mail-message-popup'>"
		"    <placeholder id='mail-message-popup-common-actions'>"
		"      <item action='copilot-pane-open-message'/>"
		"    </placeholder>"
		"  </menu>"
		"</eui>";

	static const EUIActionEntry entries[] = {
		{
			"copilot-todo-bar-toggle",
			"x-office-calendar-symbolic",
			"_To-Do Bar",
			NULL,
			"Show or hide the To-Do / Calendar side pane",
			on_action_todo_toggle_activate,
			NULL,
			"false",
			on_action_todo_toggle_state
		},
		{
			"copilot-pane-toggle",
			"evolution-copilot",
			"_Copilot",
			"<Control><Alt>c",
			"Show or hide the Outlook Copilot side pane for the current email",
			on_action_copilot_toggle_activate,
			NULL,
			"false",
			on_action_copilot_toggle_state
		},
		{
			"copilot-pane-open-message",
			"evolution-copilot",
			"Open in _Copilot",
			NULL,
			"Open this email in the Outlook Copilot side pane",
			on_action_copilot_open_message,
			NULL,
			NULL,
			NULL
		}
	};

	if (self->ui_initialized)
		return;

	ui_manager = e_shell_view_get_ui_manager (shell_view);
	if (!ui_manager)
		return;

	self->ui_initialized = TRUE;

	e_ui_manager_freeze (ui_manager);
	e_ui_manager_add_actions_with_eui_data (
		ui_manager,
		"mail",
		NULL,
		entries,
		G_N_ELEMENTS (entries),
		self,
		eui);
	self->toggle_action = e_ui_manager_get_action (ui_manager, "copilot-pane-toggle");
	self->todo_btn_action = e_ui_manager_get_action (ui_manager, "copilot-todo-bar-toggle");
	e_ui_manager_thaw (ui_manager);

	/* Keep our To-Do Bar toolbar button synced with Evolution's native mail-to-do-bar */
	{
		EUIAction *native_todo = e_ui_manager_get_action (ui_manager, "mail-to-do-bar");
		if (native_todo) {
			g_signal_connect_object (native_todo, "notify::active",
			                         G_CALLBACK (on_native_todo_active_notify), self, 0);
		}
	}
	sync_todo_button_state (self);

	g_debug ("evolution-copilot-pane: registered UI actions (toggle_action=%p)", (gpointer) self->toggle_action);
	attach_pane_if_ready (self);
}

static void
on_shell_view_init_ui_data (EShellView *shell_view, gpointer user_data)
{
	ECopilotShellViewExt *self = E_COPILOT_SHELL_VIEW_EXT (user_data);
	setup_ui_if_ready (self, shell_view);
}

static gboolean
on_idle_attach (gpointer user_data)
{
	ECopilotShellViewExt *self = E_COPILOT_SHELL_VIEW_EXT (user_data);
	EShellView *shell_view = E_SHELL_VIEW (e_extension_get_extensible (E_EXTENSION (self)));
	setup_ui_if_ready (self, shell_view);
	attach_pane_if_ready (self);
	return G_SOURCE_REMOVE;
}

static void
e_copilot_shell_view_ext_constructed (GObject *object)
{
	ECopilotShellViewExt *self = E_COPILOT_SHELL_VIEW_EXT (object);
	EExtensible *extensible;
	EShellView *shell_view;

	G_OBJECT_CLASS (e_copilot_shell_view_ext_parent_class)->constructed (object);

	extensible = e_extension_get_extensible (E_EXTENSION (self));
	if (!E_IS_SHELL_VIEW (extensible))
		return;

	shell_view = E_SHELL_VIEW (extensible);
	if (g_strcmp0 (e_shell_view_get_name (shell_view), "mail") != 0)
		return;

	g_debug ("evolution-copilot-pane: attached to mail EShellView");

	/* Register our bundled Copilot SVG icon directory with GTK's default icon theme */
	{
		GtkIconTheme *icon_theme = gtk_icon_theme_get_default ();
		if (icon_theme) {
			gchar *icon_dir = g_build_filename (COPILOT_PANE_DATADIR, "icons", NULL);
			gtk_icon_theme_append_search_path (icon_theme, icon_dir);
			g_free (icon_dir);
		}
	}

	/* Register UI right away if EUIManager is already initialized (usual case,
	 * since EShellView loads extensions after emitting init-ui-data), and also
	 * hook init-ui-data + idle as belt-and-suspenders. */
	setup_ui_if_ready (self, shell_view);

	g_signal_connect_object (shell_view, "init-ui-data",
	                         G_CALLBACK (on_shell_view_init_ui_data), self, 0);

	g_idle_add_full (G_PRIORITY_DEFAULT_IDLE, on_idle_attach,
	                 g_object_ref (self), g_object_unref);
}

static void
e_copilot_shell_view_ext_dispose (GObject *object)
{
	ECopilotShellViewExt *self = E_COPILOT_SHELL_VIEW_EXT (object);

	if (self->restore_todo_on_close) {
		self->restore_todo_on_close = FALSE;
		set_todo_bar_active (self, TRUE);
	}

	if (self->debounce_id) {
		g_source_remove (self->debounce_id);
		self->debounce_id = 0;
	}
	if (self->prewarm_id) {
		g_source_remove (self->prewarm_id);
		self->prewarm_id = 0;
	}
	if (self->resolve_cancellable) {
		g_cancellable_cancel (self->resolve_cancellable);
		g_clear_object (&self->resolve_cancellable);
	}

	g_clear_object (&self->resolver);
	g_clear_object (&self->current_folder);
	g_clear_pointer (&self->current_uid, g_free);
	g_clear_pointer (&self->current_subject, g_free);
	g_clear_pointer (&self->loaded_uid, g_free);

	G_OBJECT_CLASS (e_copilot_shell_view_ext_parent_class)->dispose (object);
}

static void
e_copilot_shell_view_ext_class_init (ECopilotShellViewExtClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	EExtensionClass *extension_class = E_EXTENSION_CLASS (klass);

	object_class->constructed = e_copilot_shell_view_ext_constructed;
	object_class->dispose = e_copilot_shell_view_ext_dispose;

	extension_class->extensible_type = E_TYPE_SHELL_VIEW;
}

static void
e_copilot_shell_view_ext_class_finalize (ECopilotShellViewExtClass *klass)
{
}

static void
e_copilot_shell_view_ext_init (ECopilotShellViewExt *self)
{
	self->saved_pane_width = DEFAULT_PANE_WIDTH;
}

void
e_copilot_shell_view_ext_type_register (GTypeModule *type_module)
{
	e_copilot_shell_view_ext_register_type (type_module);
}
