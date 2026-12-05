#ifndef E_COPILOT_PANE_H
#define E_COPILOT_PANE_H

#include <gtk/gtk.h>

G_BEGIN_DECLS

#define E_TYPE_COPILOT_PANE (e_copilot_pane_get_type ())
G_DECLARE_FINAL_TYPE (ECopilotPane, e_copilot_pane, E, COPILOT_PANE, GtkBox)

GtkWidget *e_copilot_pane_new (void);

void e_copilot_pane_prewarm (ECopilotPane *pane);

void e_copilot_pane_load_url (ECopilotPane *pane,
                              const gchar *url,
                              const gchar *subject_hint);

void e_copilot_pane_set_loading (ECopilotPane *pane,
                                 const gchar *status_text);

void e_copilot_pane_set_error (ECopilotPane *pane,
                               const gchar *message);

void e_copilot_pane_set_sync_needed (ECopilotPane *pane,
                                     gboolean needed,
                                     const gchar *subject_hint);

gboolean e_copilot_pane_get_auto_follow (ECopilotPane *pane);
void e_copilot_pane_set_auto_follow (ECopilotPane *pane, gboolean auto_follow);

G_END_DECLS

#endif /* E_COPILOT_PANE_H */
