#ifndef E_COPILOT_RESOLVER_H
#define E_COPILOT_RESOLVER_H

#include <glib-object.h>
#include <gio/gio.h>
#include <camel/camel.h>
#include <libedataserver/libedataserver.h>

G_BEGIN_DECLS

#define E_TYPE_COPILOT_RESOLVER (e_copilot_resolver_get_type ())
G_DECLARE_FINAL_TYPE (ECopilotResolver, e_copilot_resolver, E, COPILOT_RESOLVER, GObject)

typedef enum {
	E_COPILOT_BACKEND_UNSUPPORTED = 0,
	E_COPILOT_BACKEND_EWS,
	E_COPILOT_BACKEND_GRAPH
} ECopilotBackendType;

ECopilotResolver *e_copilot_resolver_new (ESourceRegistry *registry);

ECopilotBackendType e_copilot_resolver_get_folder_backend (CamelFolder *folder);
gboolean e_copilot_resolver_is_folder_supported (CamelFolder *folder);

void e_copilot_resolver_resolve_async (ECopilotResolver *resolver,
                                       CamelFolder *folder,
                                       const gchar *message_uid,
                                       GCancellable *cancellable,
                                       GAsyncReadyCallback callback,
                                       gpointer user_data);

gchar *e_copilot_resolver_resolve_finish (ECopilotResolver *resolver,
                                          GAsyncResult *result,
                                          GError **error);

G_END_DECLS

#endif /* E_COPILOT_RESOLVER_H */
