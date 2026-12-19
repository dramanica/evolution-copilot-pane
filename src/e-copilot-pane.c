#include "config.h"
#include "e-copilot-pane.h"

#include <webkit2/webkit2.h>
#include <gdk/gdkkeysyms.h>
#include <json-glib/json-glib.h>
#include <glib/gstdio.h>
#include <stdio.h>
#include <string.h>

#define VIRTUAL_OWA_WIDTH 1800
#define COPILOT_USER_AGENT \
	"Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) " \
	"AppleWebKit/605.1.15 (KHTML, like Gecko) " \
	"Version/18.3 Safari/605.1.15"

struct _ECopilotPane {
	GtkBox parent_instance;

	GtkWidget *status_label;
	GtkWidget *sync_btn;
	GtkWidget *auto_btn;
	GtkWidget *peek_btn;
	GtkWidget *browser_btn;
	GtkWidget *close_btn;

	GtkWidget *overlay;
	GtkWidget *scroller;
	GtkWidget *loading_cover;
	GtkWidget *cover_spinner;
	GtkWidget *cover_label;
	GtkWidget *info_bar;
	GtkWidget *info_label;

	WebKitWebContext *web_ctx;
	WebKitUserContentManager *ucm;
	WebKitWebView *webview;

	gchar *current_url;
	gchar *current_subject;
	gboolean peek_mode;
	gboolean auth_mode;
	gboolean web_initialized;
	gboolean owa_warm;
	gboolean prewarming;

	GtkWidget *connected_toplevel;
	gulong toplevel_key_handler_id;
};

enum {
	SIGNAL_SYNC_REQUESTED,
	SIGNAL_CLOSE_REQUESTED,
	SIGNAL_AUTO_FOLLOW_CHANGED,
	LAST_SIGNAL
};

static guint signals[LAST_SIGNAL] = { 0 };

G_DEFINE_TYPE (ECopilotPane, e_copilot_pane, GTK_TYPE_BOX)

static void
debug_log (const gchar *fmt, ...)
{
	va_list args;
	gchar *msg;
	gchar *dir;
	gchar *path;
	GDateTime *now;
	gchar *ts;
	FILE *fp;

	dir = g_build_filename (g_get_user_data_dir (), "evolution", "copilot-pane", NULL);
	g_mkdir_with_parents (dir, 0700);
	path = g_build_filename (dir, "debug.log", NULL);

	va_start (args, fmt);
	msg = g_strdup_vprintf (fmt, args);
	va_end (args);

	now = g_date_time_new_now_local ();
	ts = g_date_time_format (now, "%H:%M:%S");
	fp = g_fopen (path, "a");
	if (fp) {
		fprintf (fp, "[%s] %s\n", ts, msg);
		fclose (fp);
	}

	g_date_time_unref (now);
	g_free (ts);
	g_free (msg);
	g_free (path);
	g_free (dir);
}

static gboolean
on_toplevel_key_press (GtkWidget *window,
                       GdkEventKey *event,
                       gpointer user_data)
{
	ECopilotPane *self = E_COPILOT_PANE (user_data);
	GtkWidget *focus;
	GdkModifierType mods;

	if (!self->webview || !gtk_widget_get_visible (GTK_WIDGET (self)))
		return FALSE;

	focus = gtk_window_get_focus (GTK_WINDOW (window));
	if (!focus ||
	    (focus != GTK_WIDGET (self->webview) &&
	     !gtk_widget_is_ancestor (focus, GTK_WIDGET (self->webview))))
		return FALSE;

	/* Allow Ctrl+Alt+C to still toggle/close the Copilot pane */
	mods = event->state & gtk_accelerator_get_default_mod_mask ();
	if (mods == (GDK_CONTROL_MASK | GDK_MOD1_MASK) &&
	    (event->keyval == GDK_KEY_c || event->keyval == GDK_KEY_C))
		return FALSE;

	/* Propagate key directly to the focused WebKitWebView BEFORE Evolution's
	 * GtkWindow accelerators / single-key mail shortcuts intercept it! */
	gtk_window_propagate_key_event (GTK_WINDOW (window), event);
	return TRUE;
}

static void
on_pane_hierarchy_changed (GtkWidget *widget,
                           GtkWidget *previous_toplevel,
                           gpointer user_data)
{
	ECopilotPane *self = E_COPILOT_PANE (widget);
	GtkWidget *toplevel;

	if (self->connected_toplevel && self->toplevel_key_handler_id) {
		g_signal_handler_disconnect (self->connected_toplevel, self->toplevel_key_handler_id);
		self->connected_toplevel = NULL;
		self->toplevel_key_handler_id = 0;
	}

	toplevel = gtk_widget_get_toplevel (widget);
	if (GTK_IS_WINDOW (toplevel)) {
		self->connected_toplevel = toplevel;
		self->toplevel_key_handler_id = g_signal_connect (
			toplevel, "key-press-event",
			G_CALLBACK (on_toplevel_key_press), self);
	}
}

static gboolean
on_webview_button_press (GtkWidget *widget,
                         GdkEventButton *event,
                         gpointer user_data)
{
	gtk_widget_grab_focus (widget);
	return FALSE;
}

/* Files dropped onto the pane go straight to OWA, which can leave it in a
 * state where it no longer opens deep-linked messages, even after restarts
 * (December 2026: a PDF drop broke the pane until its WebKit storage was
 * reset). Refuse any drag that carries files (text/uri-list), unless it
 * started inside the web view itself. */
static gboolean
is_file_drag_from_outside (GtkWidget *widget,
                           GdkDragContext *context)
{
	GList *l;

	if (gtk_drag_get_source_widget (context) == widget)
		return FALSE;

	for (l = gdk_drag_context_list_targets (context); l; l = l->next) {
		gchar *name = gdk_atom_name (GDK_POINTER_TO_ATOM (l->data));
		gboolean is_files = g_strcmp0 (name, "text/uri-list") == 0;

		g_free (name);
		if (is_files)
			return TRUE;
	}

	return FALSE;
}

static gboolean
on_webview_drag_motion (GtkWidget *widget,
                        GdkDragContext *context,
                        gint x,
                        gint y,
                        guint time_,
                        gpointer user_data)
{
	if (!is_file_drag_from_outside (widget, context))
		return FALSE;

	gdk_drag_status (context, 0, time_);
	return TRUE;
}

static gboolean
on_webview_drag_drop (GtkWidget *widget,
                      GdkDragContext *context,
                      gint x,
                      gint y,
                      guint time_,
                      gpointer user_data)
{
	if (!is_file_drag_from_outside (widget, context))
		return FALSE;

	gtk_drag_finish (context, FALSE, FALSE, time_);
	return TRUE;
}

static void
on_webview_drag_leave (GtkWidget *widget,
                       GdkDragContext *context,
                       guint time_,
                       gpointer user_data)
{
	/* WebKit never saw this drag enter: keep its leave handler out too. */
	if (is_file_drag_from_outside (widget, context))
		g_signal_stop_emission_by_name (widget, "drag-leave");
}

static gboolean
is_microsoft_or_auth_host (const gchar *uri)
{
	GUri *guri;
	const gchar *host;
	gboolean allowed = FALSE;
	static const gchar *const suffixes[] = {
		"outlook.cloud.microsoft",
		"outlook.office.com",
		"outlook.office365.com",
		"m365.cloud.microsoft",
		"microsoft.com",
		"microsoftonline.com",
		"office.com",
		"office365.com",
		"live.com",
		"duosecurity.com",
		"okta.com",
		NULL
	};

	if (!uri || g_str_has_prefix (uri, "about:") || g_str_has_prefix (uri, "blob:"))
		return TRUE;

	guri = g_uri_parse (uri, G_URI_FLAGS_NONE, NULL);
	if (!guri)
		return FALSE;

	host = g_uri_get_host (guri);
	if (host) {
		for (gsize i = 0; suffixes[i]; i++) {
			gsize hlen = strlen (host);
			gsize slen = strlen (suffixes[i]);
			if (g_ascii_strcasecmp (host, suffixes[i]) == 0 ||
			    (hlen > slen &&
			     host[hlen - slen - 1] == '.' &&
			     g_ascii_strcasecmp (host + hlen - slen, suffixes[i]) == 0)) {
				allowed = TRUE;
				break;
			}
		}
		if (!allowed) {
			gchar *lower = g_ascii_strdown (host, -1);
			if (strstr (lower, "login") || strstr (lower, "sso") ||
			    strstr (lower, "idp") || strstr (lower, "shibboleth") ||
			    strstr (lower, "adfs"))
				allowed = TRUE;
			g_free (lower);
		}
	}
	g_uri_unref (guri);
	return allowed;
}

static gchar *
load_asset_text (const gchar *filename)
{
	gchar *user_path;
	gchar *sys_path;
	gchar *contents = NULL;

	user_path = g_build_filename (g_get_user_config_dir (), "evolution", "copilot-pane", filename, NULL);
	if (g_file_get_contents (user_path, &contents, NULL, NULL)) {
		g_free (user_path);
		return contents;
	}
	g_free (user_path);

	sys_path = g_build_filename (COPILOT_PANE_DATADIR, filename, NULL);
	if (g_file_get_contents (sys_path, &contents, NULL, NULL)) {
		g_free (sys_path);
		return contents;
	}
	g_free (sys_path);

	return NULL;
}

static gint
get_visible_pane_width (ECopilotPane *self)
{
	gint w = gtk_widget_get_allocated_width (self->scroller);
	return (w > 200) ? w : 460;
}

typedef enum {
	LAYOUT_VIRTUAL_ISOLATED = 0, /* 1800px virtual desktop clipped to paneWidth (no scrollbar) */
	LAYOUT_VIRTUAL_PEEK,         /* 1800px virtual desktop with scrollbars so reading pane stays mounted */
	LAYOUT_FIT_AUTH              /* Fit pane width for centered Entra ID login card */
} PaneLayoutMode;

static void
set_layout_mode (ECopilotPane *self, PaneLayoutMode mode)
{
	if (!self->webview)
		return;

	if (mode == LAYOUT_VIRTUAL_ISOLATED) {
		gtk_widget_set_size_request (GTK_WIDGET (self->webview), VIRTUAL_OWA_WIDTH, -1);
		gtk_scrolled_window_set_overlay_scrolling (GTK_SCROLLED_WINDOW (self->scroller), TRUE);
		gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (self->scroller),
		                                GTK_POLICY_EXTERNAL, GTK_POLICY_NEVER);
		GtkAdjustment *hadj = gtk_scrolled_window_get_hadjustment (GTK_SCROLLED_WINDOW (self->scroller));
		if (hadj)
			gtk_adjustment_set_value (hadj, 0.0);
	} else if (mode == LAYOUT_VIRTUAL_PEEK) {
		gtk_widget_set_size_request (GTK_WIDGET (self->webview), VIRTUAL_OWA_WIDTH, -1);
		gtk_scrolled_window_set_overlay_scrolling (GTK_SCROLLED_WINDOW (self->scroller), FALSE);
		gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (self->scroller),
		                                GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
		GtkAdjustment *hadj = gtk_scrolled_window_get_hadjustment (GTK_SCROLLED_WINDOW (self->scroller));
		if (hadj)
			gtk_adjustment_set_value (hadj, 520.0);
	} else {
		gtk_widget_set_size_request (GTK_WIDGET (self->webview), -1, -1);
		gtk_scrolled_window_set_overlay_scrolling (GTK_SCROLLED_WINDOW (self->scroller), TRUE);
		gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (self->scroller),
		                                GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
	}
}

static void
show_cover (ECopilotPane *self, const gchar *text, gboolean spinning)
{
	gtk_label_set_text (GTK_LABEL (self->cover_label), text ? text : "");
	if (spinning) {
		gtk_spinner_start (GTK_SPINNER (self->cover_spinner));
		gtk_widget_show (self->cover_spinner);
	} else {
		gtk_spinner_stop (GTK_SPINNER (self->cover_spinner));
		gtk_widget_hide (self->cover_spinner);
	}
	/* Keep scroller/WebView mapped at 1800px for layout, but visually invisible
	 * so OWA page transitions never bleed through Wayland EGL compositing. */
	if (self->scroller)
		gtk_widget_set_opacity (self->scroller, 0.0);
	gtk_widget_show (self->loading_cover);
}

static void
hide_cover (ECopilotPane *self)
{
	gtk_spinner_stop (GTK_SPINNER (self->cover_spinner));
	gtk_widget_hide (self->loading_cover);
	if (self->scroller)
		gtk_widget_set_opacity (self->scroller, 1.0);
}

static void
show_banner (ECopilotPane *self, const gchar *text)
{
	if (text && *text) {
		gtk_label_set_text (GTK_LABEL (self->info_label), text);
		gtk_widget_show (self->info_bar);
	} else {
		gtk_widget_hide (self->info_bar);
	}
}

static void
run_js_fire_and_forget (ECopilotPane *self, const gchar *script)
{
	if (!self->webview || !script)
		return;
	webkit_web_view_evaluate_javascript (self->webview, script, -1, NULL, NULL, NULL, NULL, NULL);
}

static void
on_script_message_received (WebKitUserContentManager *ucm,
                            WebKitJavascriptResult *js_result,
                            gpointer user_data)
{
	ECopilotPane *self = E_COPILOT_PANE (user_data);
	JSCValue *val = webkit_javascript_result_get_js_value (js_result);
	gchar *raw;
	JsonParser *parser;

	if (!val || !jsc_value_is_string (val))
		return;

	raw = jsc_value_to_string (val);
	if (!raw)
		return;

	parser = json_parser_new ();
	if (json_parser_load_from_data (parser, raw, -1, NULL)) {
		JsonNode *root = json_parser_get_root (parser);
		if (root && JSON_NODE_HOLDS_OBJECT (root)) {
			JsonObject *obj = json_node_get_object (root);
			const gchar *state = json_object_has_member (obj, "state")
				? json_object_get_string_member (obj, "state") : "";
			const gchar *detail = json_object_has_member (obj, "detail")
				? json_object_get_string_member (obj, "detail") : "";

			debug_log ("JS state=%s detail=%s", state, detail);

			if (g_strcmp0 (state, "prewarmed") == 0) {
				self->prewarming = FALSE;
				self->auth_mode = FALSE;
				self->owa_warm = TRUE;
				debug_log ("Background prewarm complete!");
			} else if (g_strcmp0 (state, "ready") == 0) {
				self->prewarming = FALSE;
				self->auth_mode = FALSE;
				self->owa_warm = TRUE;
				if (!self->peek_mode)
					set_layout_mode (self, LAYOUT_VIRTUAL_ISOLATED);
				hide_cover (self);
				show_banner (self, NULL);
				if (self->current_subject && *self->current_subject)
					gtk_label_set_text (GTK_LABEL (self->status_label), self->current_subject);
				else
					gtk_label_set_text (GTK_LABEL (self->status_label), "Copilot ready");
			} else if (g_strcmp0 (state, "fallback_reload") == 0) {
				self->prewarming = FALSE;
				self->owa_warm = FALSE;
				if (self->webview && self->current_url && *self->current_url) {
					if (!self->peek_mode)
						show_cover (self, "Opening email in Copilot...", TRUE);
					webkit_web_view_load_uri (self->webview, self->current_url);
				}
			} else if (g_strcmp0 (state, "auth") == 0) {
				self->prewarming = FALSE;
				self->auth_mode = TRUE;
				self->owa_warm = FALSE;
				if (gtk_widget_get_visible (GTK_WIDGET (self))) {
					set_layout_mode (self, LAYOUT_FIT_AUTH);
					hide_cover (self);
					show_banner (self, "Sign in to Microsoft 365 to enable Copilot.");
					gtk_label_set_text (GTK_LABEL (self->status_label), "Sign in required");
				}
			} else if (g_strcmp0 (state, "loading") == 0) {
				if (!self->peek_mode) {
					show_cover (self, detail && *detail ? detail : "Opening Copilot...", TRUE);
					gtk_label_set_text (GTK_LABEL (self->status_label),
					                    detail && *detail ? detail : "Loading...");
				}
			} else if (g_strcmp0 (state, "timeout") == 0) {
				hide_cover (self);
				show_banner (self, "Could not isolate Copilot automatically — click Peek to inspect Outlook.");
				gtk_label_set_text (GTK_LABEL (self->status_label), "Copilot timed out");
			} else if (g_strcmp0 (state, "peek") == 0) {
				hide_cover (self);
				gtk_label_set_text (GTK_LABEL (self->status_label), "Peek: Full Outlook");
			}
		}
	}

	g_object_unref (parser);
	g_free (raw);
}

static void
on_load_changed (WebKitWebView *view,
                 WebKitLoadEvent event,
                 gpointer user_data)
{
	ECopilotPane *self = E_COPILOT_PANE (user_data);
	const gchar *uri = webkit_web_view_get_uri (view);

	if (event == WEBKIT_LOAD_COMMITTED && uri) {
		/* Ignore brief device.login.microsoftonline.com silent SSO bounce;
		 * only drop the loading cover for interactive login pages. */
		gboolean is_silent_sso = (strstr (uri, "device.login.microsoftonline.com") != NULL);
		if (!is_silent_sso &&
		    (strstr (uri, "login.microsoftonline.com") ||
		     strstr (uri, "login.live.com") ||
		     strstr (uri, "shibboleth") ||
		     strstr (uri, "adfs"))) {
			self->auth_mode = TRUE;
			set_layout_mode (self, LAYOUT_FIT_AUTH);
			hide_cover (self);
			show_banner (self, "Sign in to Microsoft 365 to enable Copilot.");
		} else if (!self->peek_mode &&
		           (strstr (uri, "outlook.cloud.microsoft") || strstr (uri, "outlook.office.com"))) {
			self->auth_mode = FALSE;
			set_layout_mode (self, LAYOUT_VIRTUAL_ISOLATED);
		}
	} else if (event == WEBKIT_LOAD_FINISHED && !self->peek_mode) {
		if (self->prewarming) {
			gchar *js = g_strdup_printf (
				"window.__evoCopilot && window.__evoCopilot.startPrewarm(%d);",
				get_visible_pane_width (self));
			run_js_fire_and_forget (self, js);
			g_free (js);
		} else {
			JsonGenerator *gen = json_generator_new ();
			JsonNode *node = json_node_new (JSON_NODE_VALUE);
			json_node_set_string (node, self->current_url ? self->current_url : "");
			json_generator_set_root (gen, node);
			gchar *url_json = json_generator_to_data (gen, NULL);
			gchar *js = g_strdup_printf (
				"window.__evoCopilot && window.__evoCopilot.startIsolation(%d, %s);",
				get_visible_pane_width (self), url_json);
			run_js_fire_and_forget (self, js);
			g_free (js);
			g_free (url_json);
			json_node_free (node);
			g_object_unref (gen);
		}
	}
}

static gboolean
on_load_failed (WebKitWebView *view,
                WebKitLoadEvent event,
                gchar *failing_uri,
                GError *error,
                gpointer user_data)
{
	ECopilotPane *self = E_COPILOT_PANE (user_data);
	if (g_error_matches (error, WEBKIT_NETWORK_ERROR, WEBKIT_NETWORK_ERROR_CANCELLED) ||
	    g_error_matches (error, WEBKIT_POLICY_ERROR, WEBKIT_POLICY_ERROR_FRAME_LOAD_INTERRUPTED_BY_POLICY_CHANGE))
		return FALSE;

	hide_cover (self);
	gchar *msg = g_strdup_printf ("Failed to load Outlook: %s", error ? error->message : "unknown error");
	show_banner (self, msg);
	gtk_label_set_text (GTK_LABEL (self->status_label), "Load failed");
	g_free (msg);
	return FALSE;
}

static GtkWidget *
on_create_popup (WebKitWebView *parent_view,
                 WebKitNavigationAction *nav_action,
                 gpointer user_data)
{
	ECopilotPane *self = E_COPILOT_PANE (user_data);
	WebKitURIRequest *req = webkit_navigation_action_get_request (nav_action);
	const gchar *uri = req ? webkit_uri_request_get_uri (req) : NULL;

	/* Open external non-Microsoft links (e.g. Copilot web citations) in system browser */
	if (uri && *uri && !is_microsoft_or_auth_host (uri)) {
		GtkWidget *toplevel = gtk_widget_get_toplevel (GTK_WIDGET (self));
		gtk_show_uri_on_window (GTK_IS_WINDOW (toplevel) ? GTK_WINDOW (toplevel) : NULL,
		                        uri, GDK_CURRENT_TIME, NULL);
		return NULL;
	}

	GtkWidget *popup_win = gtk_window_new (GTK_WINDOW_TOPLEVEL);
	gtk_window_set_title (GTK_WINDOW (popup_win), "Microsoft 365 Sign-in");
	gtk_window_set_default_size (GTK_WINDOW (popup_win), 520, 680);
	GtkWidget *toplevel = gtk_widget_get_toplevel (GTK_WIDGET (self));
	if (GTK_IS_WINDOW (toplevel))
		gtk_window_set_transient_for (GTK_WINDOW (popup_win), GTK_WINDOW (toplevel));

	GtkWidget *popup_view = webkit_web_view_new_with_related_view (parent_view);
	webkit_web_view_set_settings (WEBKIT_WEB_VIEW (popup_view),
	                              webkit_web_view_get_settings (parent_view));
	g_signal_connect_swapped (popup_view, "ready-to-show", G_CALLBACK (gtk_widget_show_all), popup_win);
	g_signal_connect_swapped (popup_view, "close", G_CALLBACK (gtk_widget_destroy), popup_win);
	gtk_container_add (GTK_CONTAINER (popup_win), popup_view);
	return popup_view;
}

static gboolean
on_decide_policy (WebKitWebView *view,
                  WebKitPolicyDecision *decision,
                  WebKitPolicyDecisionType type,
                  gpointer user_data)
{
	ECopilotPane *self = E_COPILOT_PANE (user_data);

	if (type == WEBKIT_POLICY_DECISION_TYPE_NEW_WINDOW_ACTION) {
		WebKitNavigationPolicyDecision *nav_dec = WEBKIT_NAVIGATION_POLICY_DECISION (decision);
		WebKitNavigationAction *action = webkit_navigation_policy_decision_get_navigation_action (nav_dec);
		WebKitURIRequest *req = action ? webkit_navigation_action_get_request (action) : NULL;
		const gchar *uri = req ? webkit_uri_request_get_uri (req) : NULL;
		if (uri && *uri && !is_microsoft_or_auth_host (uri)) {
			GtkWidget *toplevel = gtk_widget_get_toplevel (GTK_WIDGET (self));
			gtk_show_uri_on_window (GTK_IS_WINDOW (toplevel) ? GTK_WINDOW (toplevel) : NULL,
			                        uri, GDK_CURRENT_TIME, NULL);
			webkit_policy_decision_ignore (decision);
			return TRUE;
		}
	}
	return FALSE;
}

static void
on_scroller_size_allocate (GtkWidget *widget,
                           GtkAllocation *alloc,
                           gpointer user_data)
{
	ECopilotPane *self = E_COPILOT_PANE (user_data);

	if (!self->webview || self->peek_mode || self->auth_mode || alloc->width < 200)
		return;

	gchar *js = g_strdup_printf (
		"window.__evoCopilot && window.__evoCopilot.setPaneWidth(%d);",
		alloc->width);
	run_js_fire_and_forget (self, js);
	g_free (js);

	GtkAdjustment *hadj = gtk_scrolled_window_get_hadjustment (GTK_SCROLLED_WINDOW (self->scroller));
	if (hadj && gtk_adjustment_get_value (hadj) != 0.0)
		gtk_adjustment_set_value (hadj, 0.0);
}

static void
ensure_webview (ECopilotPane *self)
{
	gchar *base_dir;
	gchar *data_dir;
	gchar *cache_dir;
	gchar *cookie_file;
	WebKitWebsiteDataManager *data_mgr;
	WebKitCookieManager *cookie_mgr;
	WebKitSettings *settings;
	gchar *css_text;
	gchar *js_text;

	if (self->web_initialized)
		return;
	self->web_initialized = TRUE;

	base_dir = g_build_filename (g_get_user_data_dir (), "evolution", "copilot-pane", "webkit", NULL);
	data_dir = g_build_filename (base_dir, "data", NULL);
	cache_dir = g_build_filename (base_dir, "cache", NULL);
	cookie_file = g_build_filename (base_dir, "cookies.sqlite", NULL);
	g_mkdir_with_parents (data_dir, 0700);
	g_mkdir_with_parents (cache_dir, 0700);

	data_mgr = webkit_website_data_manager_new (
		"base-data-directory", data_dir,
		"base-cache-directory", cache_dir,
		NULL);
	webkit_website_data_manager_set_itp_enabled (data_mgr, FALSE);

	cookie_mgr = webkit_website_data_manager_get_cookie_manager (data_mgr);
	webkit_cookie_manager_set_persistent_storage (cookie_mgr, cookie_file,
	                                              WEBKIT_COOKIE_PERSISTENT_STORAGE_SQLITE);
	webkit_cookie_manager_set_accept_policy (cookie_mgr, WEBKIT_COOKIE_POLICY_ACCEPT_ALWAYS);

	self->web_ctx = webkit_web_context_new_with_website_data_manager (data_mgr);
	g_object_unref (data_mgr);

	self->ucm = webkit_user_content_manager_new ();
	webkit_user_content_manager_register_script_message_handler (self->ucm, "evoCopilot");
	g_signal_connect (self->ucm, "script-message-received::evoCopilot",
	                  G_CALLBACK (on_script_message_received), self);

	css_text = load_asset_text ("inject.css");
	if (css_text) {
		WebKitUserStyleSheet *sheet = webkit_user_style_sheet_new (
			css_text,
			WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
			WEBKIT_USER_STYLE_LEVEL_USER,
			NULL, NULL);
		webkit_user_content_manager_add_style_sheet (self->ucm, sheet);
		webkit_user_style_sheet_unref (sheet);
		g_free (css_text);
	}

	js_text = load_asset_text ("inject.js");
	if (js_text) {
		WebKitUserScript *script = webkit_user_script_new (
			js_text,
			WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
			WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START,
			NULL, NULL);
		webkit_user_content_manager_add_script (self->ucm, script);
		webkit_user_script_unref (script);
		g_free (js_text);
	}

	settings = webkit_settings_new_with_settings (
		"enable-javascript", TRUE,
		"enable-html5-local-storage", TRUE,
		"enable-html5-database", TRUE,
		"enable-developer-extras", TRUE,
		"javascript-can-access-clipboard", TRUE,
		"javascript-can-open-windows-automatically", TRUE,
		"user-agent", COPILOT_USER_AGENT,
		NULL);

	self->webview = WEBKIT_WEB_VIEW (g_object_new (
		WEBKIT_TYPE_WEB_VIEW,
		"web-context", self->web_ctx,
		"user-content-manager", self->ucm,
		"settings", settings,
		NULL));
	g_object_unref (settings);

	set_layout_mode (self, LAYOUT_VIRTUAL_ISOLATED);
	gtk_widget_set_can_focus (GTK_WIDGET (self->webview), TRUE);

	g_signal_connect (self->webview, "button-press-event", G_CALLBACK (on_webview_button_press), self);
	g_signal_connect (self->webview, "drag-motion", G_CALLBACK (on_webview_drag_motion), self);
	g_signal_connect (self->webview, "drag-drop", G_CALLBACK (on_webview_drag_drop), self);
	g_signal_connect (self->webview, "drag-leave", G_CALLBACK (on_webview_drag_leave), self);
	g_signal_connect (self->webview, "load-changed", G_CALLBACK (on_load_changed), self);
	g_signal_connect (self->webview, "load-failed", G_CALLBACK (on_load_failed), self);
	g_signal_connect (self->webview, "create", G_CALLBACK (on_create_popup), self);
	g_signal_connect (self->webview, "decide-policy", G_CALLBACK (on_decide_policy), self);

	gtk_container_add (GTK_CONTAINER (self->scroller), GTK_WIDGET (self->webview));
	gtk_widget_show (GTK_WIDGET (self->webview));

	g_free (base_dir);
	g_free (data_dir);
	g_free (cache_dir);
	g_free (cookie_file);
}

static void
on_sync_clicked (GtkButton *btn, gpointer user_data)
{
	ECopilotPane *self = E_COPILOT_PANE (user_data);
	g_signal_emit (self, signals[SIGNAL_SYNC_REQUESTED], 0);
}

static void
on_close_clicked (GtkButton *btn, gpointer user_data)
{
	ECopilotPane *self = E_COPILOT_PANE (user_data);
	g_signal_emit (self, signals[SIGNAL_CLOSE_REQUESTED], 0);
}

static void
on_auto_toggled (GtkToggleButton *btn, gpointer user_data)
{
	ECopilotPane *self = E_COPILOT_PANE (user_data);
	g_signal_emit (self, signals[SIGNAL_AUTO_FOLLOW_CHANGED], 0,
	               gtk_toggle_button_get_active (btn));
}

static void
on_peek_toggled (GtkToggleButton *btn, gpointer user_data)
{
	ECopilotPane *self = E_COPILOT_PANE (user_data);
	self->peek_mode = gtk_toggle_button_get_active (btn);

	if (!self->webview)
		return;

	if (self->peek_mode) {
		hide_cover (self);
		set_layout_mode (self, LAYOUT_VIRTUAL_PEEK);
		run_js_fire_and_forget (self, "window.__evoCopilot && window.__evoCopilot.setPeekMode(true);");
	} else {
		set_layout_mode (self, LAYOUT_VIRTUAL_ISOLATED);
		gchar *js = g_strdup_printf (
			"window.__evoCopilot && window.__evoCopilot.setPaneWidth(%d);"
			"window.__evoCopilot && window.__evoCopilot.setPeekMode(false);",
			get_visible_pane_width (self));
		run_js_fire_and_forget (self, js);
		g_free (js);
	}
}

static void
on_browser_clicked (GtkButton *btn, gpointer user_data)
{
	ECopilotPane *self = E_COPILOT_PANE (user_data);
	if (!self->current_url || !*self->current_url)
		return;
	GtkWidget *toplevel = gtk_widget_get_toplevel (GTK_WIDGET (self));
	gtk_show_uri_on_window (GTK_IS_WINDOW (toplevel) ? GTK_WINDOW (toplevel) : NULL,
	                        self->current_url, GDK_CURRENT_TIME, NULL);
}

static void
e_copilot_pane_dispose (GObject *object)
{
	ECopilotPane *self = E_COPILOT_PANE (object);

	if (self->connected_toplevel && self->toplevel_key_handler_id) {
		g_signal_handler_disconnect (self->connected_toplevel, self->toplevel_key_handler_id);
		self->connected_toplevel = NULL;
		self->toplevel_key_handler_id = 0;
	}

	g_clear_pointer (&self->current_url, g_free);
	g_clear_pointer (&self->current_subject, g_free);
	g_clear_object (&self->web_ctx);
	g_clear_object (&self->ucm);
	self->webview = NULL;

	G_OBJECT_CLASS (e_copilot_pane_parent_class)->dispose (object);
}

static void
e_copilot_pane_class_init (ECopilotPaneClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	object_class->dispose = e_copilot_pane_dispose;

	signals[SIGNAL_SYNC_REQUESTED] = g_signal_new (
		"sync-requested",
		G_TYPE_FROM_CLASS (klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 0);

	signals[SIGNAL_CLOSE_REQUESTED] = g_signal_new (
		"close-requested",
		G_TYPE_FROM_CLASS (klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 0);

	signals[SIGNAL_AUTO_FOLLOW_CHANGED] = g_signal_new (
		"auto-follow-changed",
		G_TYPE_FROM_CLASS (klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 1, G_TYPE_BOOLEAN);
}

static void
e_copilot_pane_init (ECopilotPane *self)
{
	GtkWidget *header;
	GtkWidget *sep;
	GtkWidget *spin_box;
	GtkCssProvider *css;

	gtk_orientable_set_orientation (GTK_ORIENTABLE (self), GTK_ORIENTATION_VERTICAL);
	gtk_widget_set_size_request (GTK_WIDGET (self), 340, -1);
	g_signal_connect (self, "hierarchy-changed", G_CALLBACK (on_pane_hierarchy_changed), NULL);

	/* Compact header bar */
	header = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 4);
	gtk_widget_set_margin_start (header, 6);
	gtk_widget_set_margin_end (header, 4);
	gtk_widget_set_margin_top (header, 4);
	gtk_widget_set_margin_bottom (header, 4);

	self->status_label = gtk_label_new ("Copilot");
	gtk_label_set_xalign (GTK_LABEL (self->status_label), 0.0);
	gtk_label_set_ellipsize (GTK_LABEL (self->status_label), PANGO_ELLIPSIZE_END);
	gtk_box_pack_start (GTK_BOX (header), self->status_label, TRUE, TRUE, 0);

	self->sync_btn = gtk_button_new_from_icon_name ("view-refresh-symbolic", GTK_ICON_SIZE_SMALL_TOOLBAR);
	gtk_button_set_relief (GTK_BUTTON (self->sync_btn), GTK_RELIEF_NONE);
	gtk_widget_set_tooltip_text (self->sync_btn, "Open currently selected email in Copilot");
	g_signal_connect (self->sync_btn, "clicked", G_CALLBACK (on_sync_clicked), self);
	gtk_box_pack_start (GTK_BOX (header), self->sync_btn, FALSE, FALSE, 0);

	self->auto_btn = gtk_toggle_button_new_with_label ("Auto");
	gtk_button_set_relief (GTK_BUTTON (self->auto_btn), GTK_RELIEF_NONE);
	gtk_widget_set_tooltip_text (self->auto_btn, "Automatically switch Copilot when selecting a different email");
	g_signal_connect (self->auto_btn, "toggled", G_CALLBACK (on_auto_toggled), self);
	gtk_box_pack_start (GTK_BOX (header), self->auto_btn, FALSE, FALSE, 0);

	self->peek_btn = gtk_toggle_button_new_with_label ("Peek");
	gtk_button_set_relief (GTK_BUTTON (self->peek_btn), GTK_RELIEF_NONE);
	gtk_widget_set_tooltip_text (self->peek_btn, "Temporarily show full Outlook web interface");
	g_signal_connect (self->peek_btn, "toggled", G_CALLBACK (on_peek_toggled), self);
	gtk_box_pack_start (GTK_BOX (header), self->peek_btn, FALSE, FALSE, 0);

	self->browser_btn = gtk_button_new_from_icon_name ("web-browser-symbolic", GTK_ICON_SIZE_SMALL_TOOLBAR);
	gtk_button_set_relief (GTK_BUTTON (self->browser_btn), GTK_RELIEF_NONE);
	gtk_widget_set_tooltip_text (self->browser_btn, "Open email in system web browser");
	gtk_widget_set_sensitive (self->browser_btn, FALSE);
	g_signal_connect (self->browser_btn, "clicked", G_CALLBACK (on_browser_clicked), self);
	gtk_box_pack_start (GTK_BOX (header), self->browser_btn, FALSE, FALSE, 0);

	self->close_btn = gtk_button_new_from_icon_name ("window-close-symbolic", GTK_ICON_SIZE_SMALL_TOOLBAR);
	gtk_button_set_relief (GTK_BUTTON (self->close_btn), GTK_RELIEF_NONE);
	gtk_widget_set_tooltip_text (self->close_btn, "Hide Copilot pane");
	g_signal_connect (self->close_btn, "clicked", G_CALLBACK (on_close_clicked), self);
	gtk_box_pack_start (GTK_BOX (header), self->close_btn, FALSE, FALSE, 0);

	gtk_box_pack_start (GTK_BOX (self), header, FALSE, FALSE, 0);

	sep = gtk_separator_new (GTK_ORIENTATION_HORIZONTAL);
	gtk_box_pack_start (GTK_BOX (self), sep, FALSE, FALSE, 0);

	/* Non-intrusive inline info/warning banner */
	self->info_bar = gtk_info_bar_new ();
	gtk_info_bar_set_message_type (GTK_INFO_BAR (self->info_bar), GTK_MESSAGE_INFO);
	self->info_label = gtk_label_new ("");
	gtk_label_set_line_wrap (GTK_LABEL (self->info_label), TRUE);
	gtk_label_set_xalign (GTK_LABEL (self->info_label), 0.0);
	gtk_container_add (GTK_CONTAINER (gtk_info_bar_get_content_area (GTK_INFO_BAR (self->info_bar))),
	                   self->info_label);
	gtk_widget_set_no_show_all (self->info_bar, TRUE);
	gtk_box_pack_start (GTK_BOX (self), self->info_bar, FALSE, FALSE, 0);

	/* Main overlay: clipped ScrolledWindow + opaque loading cover */
	self->overlay = gtk_overlay_new ();
	self->scroller = gtk_scrolled_window_new (NULL, NULL);
	gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (self->scroller),
	                                GTK_POLICY_EXTERNAL, GTK_POLICY_NEVER);
	g_signal_connect (self->scroller, "size-allocate",
	                  G_CALLBACK (on_scroller_size_allocate), self);
	gtk_container_add (GTK_CONTAINER (self->overlay), self->scroller);

	self->loading_cover = gtk_event_box_new ();
	css = gtk_css_provider_new ();
	gtk_css_provider_load_from_data (
		css,
		"eventbox.evo-copilot-cover { background-color: @theme_base_color; }",
		-1, NULL);
	gtk_style_context_add_provider (
		gtk_widget_get_style_context (self->loading_cover),
		GTK_STYLE_PROVIDER (css),
		GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
	gtk_style_context_add_class (gtk_widget_get_style_context (self->loading_cover),
	                             "evo-copilot-cover");
	g_object_unref (css);

	spin_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 10);
	gtk_widget_set_halign (spin_box, GTK_ALIGN_CENTER);
	gtk_widget_set_valign (spin_box, GTK_ALIGN_CENTER);
	gtk_widget_set_margin_start (spin_box, 16);
	gtk_widget_set_margin_end (spin_box, 16);

	self->cover_spinner = gtk_spinner_new ();
	gtk_widget_set_size_request (self->cover_spinner, 32, 32);
	self->cover_label = gtk_label_new ("Select an Exchange / Microsoft 365 email and click Sync.");
	gtk_label_set_line_wrap (GTK_LABEL (self->cover_label), TRUE);
	gtk_label_set_justify (GTK_LABEL (self->cover_label), GTK_JUSTIFY_CENTER);

	gtk_box_pack_start (GTK_BOX (spin_box), self->cover_spinner, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (spin_box), self->cover_label, FALSE, FALSE, 0);
	gtk_container_add (GTK_CONTAINER (self->loading_cover), spin_box);
	gtk_overlay_add_overlay (GTK_OVERLAY (self->overlay), self->loading_cover);

	gtk_box_pack_start (GTK_BOX (self), self->overlay, TRUE, TRUE, 0);

	gtk_widget_show_all (GTK_WIDGET (self));
	gtk_widget_hide (self->cover_spinner);
}

GtkWidget *
e_copilot_pane_new (void)
{
	return g_object_new (E_TYPE_COPILOT_PANE, NULL);
}

void
e_copilot_pane_prewarm (ECopilotPane *self)
{
	g_return_if_fail (E_IS_COPILOT_PANE (self));

	if (self->web_initialized || self->owa_warm || self->prewarming)
		return;

	ensure_webview (self);
	self->prewarming = TRUE;
	debug_log ("Starting background prewarm of outlook.cloud.microsoft/mail/");
	webkit_web_view_load_uri (self->webview, "https://outlook.cloud.microsoft/mail/");
}

void
e_copilot_pane_load_url (ECopilotPane *self,
                         const gchar *url,
                         const gchar *subject_hint)
{
	g_return_if_fail (E_IS_COPILOT_PANE (self));
	g_return_if_fail (url != NULL && *url != '\0');

	ensure_webview (self);
	self->prewarming = FALSE;

	g_free (self->current_url);
	self->current_url = g_strdup (url);
	g_free (self->current_subject);
	self->current_subject = g_strdup (subject_hint ? subject_hint : "Copilot");

	gtk_widget_set_sensitive (self->browser_btn, TRUE);
	gtk_style_context_remove_class (gtk_widget_get_style_context (self->sync_btn), "suggested-action");
	show_banner (self, NULL);

	if (!self->peek_mode) {
		self->auth_mode = FALSE;
		set_layout_mode (self, LAYOUT_VIRTUAL_ISOLATED);
		show_cover (self, self->owa_warm ? "Switching email..." : "Opening email in Copilot...", TRUE);
	}
	gtk_label_set_text (GTK_LABEL (self->status_label),
	                    self->owa_warm ? "Switching email..." : "Loading email...");

	/* Log URL structure (host + folder segment only, never full IDs) */
	{
		GUri *u = g_uri_parse (url, G_URI_FLAGS_NONE, NULL);
		if (u) {
			const gchar *p = g_uri_get_path (u);
			gchar **parts = p ? g_strsplit (p, "/", 5) : NULL;
			debug_log ("load_url warm=%d host=%s seg1=%s seg2=%s seg3=%s",
			           self->owa_warm,
			           g_uri_get_host (u) ? g_uri_get_host (u) : "",
			           (parts && parts[1]) ? parts[1] : "",
			           (parts && parts[2]) ? parts[2] : "",
			           (parts && parts[3]) ? parts[3] : "");
			g_strfreev (parts);
			g_uri_unref (u);
		}
	}

	/* Fast in-place SPA navigation when OWA is already warm (falls back automatically
	 * to full webkit_web_view_load_uri if OWA does not switch within ~2s). */
	const gchar *cur_uri = webkit_web_view_get_uri (self->webview);
	if (self->owa_warm && cur_uri &&
	    (strstr (cur_uri, "outlook.cloud.microsoft") || strstr (cur_uri, "outlook.office.com"))) {
		JsonGenerator *gen = json_generator_new ();
		JsonNode *node = json_node_new (JSON_NODE_VALUE);
		json_node_set_string (node, url);
		json_generator_set_root (gen, node);
		gchar *url_json = json_generator_to_data (gen, NULL);
		gchar *js = g_strdup_printf (
			"if (window.__evoCopilot && window.__evoCopilot.navigateFast) {"
			"  window.__evoCopilot.navigateFast(%s, %d);"
			"} else if (window.webkit && window.webkit.messageHandlers && window.webkit.messageHandlers.evoCopilot) {"
			"  window.webkit.messageHandlers.evoCopilot.postMessage(JSON.stringify({state:'fallback_reload',detail:'no_js'}));"
			"}",
			url_json, get_visible_pane_width (self));
		run_js_fire_and_forget (self, js);
		g_free (js);
		g_free (url_json);
		json_node_free (node);
		g_object_unref (gen);
		return;
	}

	webkit_web_view_load_uri (self->webview, url);
}

void
e_copilot_pane_set_loading (ECopilotPane *self,
                            const gchar *status_text)
{
	g_return_if_fail (E_IS_COPILOT_PANE (self));
	show_banner (self, NULL);
	if (!self->peek_mode)
		show_cover (self, status_text ? status_text : "Resolving email...", TRUE);
	gtk_label_set_text (GTK_LABEL (self->status_label),
	                    status_text ? status_text : "Resolving...");
}

void
e_copilot_pane_set_error (ECopilotPane *self,
                          const gchar *message)
{
	g_return_if_fail (E_IS_COPILOT_PANE (self));
	show_cover (self, message ? message : "Cannot open this email in Copilot.", FALSE);
	gtk_label_set_text (GTK_LABEL (self->status_label), "Unavailable");
}

void
e_copilot_pane_set_sync_needed (ECopilotPane *self,
                                gboolean needed,
                                const gchar *subject_hint)
{
	GtkStyleContext *ctx;
	g_return_if_fail (E_IS_COPILOT_PANE (self));

	ctx = gtk_widget_get_style_context (self->sync_btn);
	if (needed) {
		gtk_style_context_add_class (ctx, "suggested-action");
		if (subject_hint && *subject_hint) {
			gchar *tip = g_strdup_printf ("Sync Copilot to: %s", subject_hint);
			gtk_widget_set_tooltip_text (self->sync_btn, tip);
			g_free (tip);
		}
	} else {
		gtk_style_context_remove_class (ctx, "suggested-action");
		gtk_widget_set_tooltip_text (self->sync_btn, "Reload current email in Copilot");
	}
}

gboolean
e_copilot_pane_get_auto_follow (ECopilotPane *self)
{
	g_return_val_if_fail (E_IS_COPILOT_PANE (self), FALSE);
	return gtk_toggle_button_get_active (GTK_TOGGLE_BUTTON (self->auto_btn));
}

void
e_copilot_pane_set_auto_follow (ECopilotPane *self, gboolean auto_follow)
{
	g_return_if_fail (E_IS_COPILOT_PANE (self));
	gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (self->auto_btn), auto_follow);
}
