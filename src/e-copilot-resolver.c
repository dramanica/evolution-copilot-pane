#include "e-copilot-resolver.h"

#include <libsoup/soup.h>
#include <json-glib/json-glib.h>
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <string.h>

#define EWS_DEFAULT_URL "https://outlook.office365.com/EWS/Exchange.asmx"
#define OWA_BASE_URL    "https://outlook.cloud.microsoft/mail"
#define CACHE_MAX_ITEMS 512

struct _ECopilotResolver {
	GObject parent_instance;

	ESourceRegistry *registry;
	SoupSession *soup_session;
	GHashTable *url_cache; /* cache_key -> resolved OWA URL */
};

G_DEFINE_TYPE (ECopilotResolver, e_copilot_resolver, G_TYPE_OBJECT)

typedef struct {
	ECopilotBackendType backend;
	gchar *cache_key;
	gchar *folder_name;
	gchar *message_uid;
	gchar *ews_url;
} ResolveData;

static void
resolve_data_free (ResolveData *data)
{
	if (!data)
		return;
	g_free (data->cache_key);
	g_free (data->folder_name);
	g_free (data->message_uid);
	g_free (data->ews_url);
	g_free (data);
}

static void
e_copilot_resolver_dispose (GObject *object)
{
	ECopilotResolver *self = E_COPILOT_RESOLVER (object);

	g_clear_object (&self->registry);
	g_clear_object (&self->soup_session);
	g_clear_pointer (&self->url_cache, g_hash_table_unref);

	G_OBJECT_CLASS (e_copilot_resolver_parent_class)->dispose (object);
}

static void
e_copilot_resolver_class_init (ECopilotResolverClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	object_class->dispose = e_copilot_resolver_dispose;
}

static void
e_copilot_resolver_init (ECopilotResolver *self)
{
	self->soup_session = soup_session_new ();
	soup_session_set_timeout (self->soup_session, 20);
	self->url_cache = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
}

ECopilotResolver *
e_copilot_resolver_new (ESourceRegistry *registry)
{
	ECopilotResolver *self;

	g_return_val_if_fail (E_IS_SOURCE_REGISTRY (registry), NULL);

	self = g_object_new (E_TYPE_COPILOT_RESOLVER, NULL);
	self->registry = g_object_ref (registry);
	return self;
}

ECopilotBackendType
e_copilot_resolver_get_folder_backend (CamelFolder *folder)
{
	CamelStore *store;
	CamelProvider *provider;

	if (!CAMEL_IS_FOLDER (folder))
		return E_COPILOT_BACKEND_UNSUPPORTED;

	store = camel_folder_get_parent_store (folder);
	if (!CAMEL_IS_STORE (store))
		return E_COPILOT_BACKEND_UNSUPPORTED;

	provider = camel_service_get_provider (CAMEL_SERVICE (store));
	if (!provider || !provider->protocol)
		return E_COPILOT_BACKEND_UNSUPPORTED;

	if (g_ascii_strcasecmp (provider->protocol, "ews") == 0)
		return E_COPILOT_BACKEND_EWS;

	if (g_ascii_strcasecmp (provider->protocol, "microsoft365") == 0)
		return E_COPILOT_BACKEND_GRAPH;

	return E_COPILOT_BACKEND_UNSUPPORTED;
}

gboolean
e_copilot_resolver_is_folder_supported (CamelFolder *folder)
{
	return e_copilot_resolver_get_folder_backend (folder) != E_COPILOT_BACKEND_UNSUPPORTED;
}

static const gchar *
well_known_folder_segment (const gchar *folder_full_name)
{
	if (!folder_full_name || !*folder_full_name)
		return NULL;

	if (g_ascii_strcasecmp (folder_full_name, "Inbox") == 0)
		return "inbox";
	if (g_ascii_strcasecmp (folder_full_name, "Archive") == 0)
		return "archive";
	if (g_ascii_strcasecmp (folder_full_name, "Sent Items") == 0 ||
	    g_ascii_strcasecmp (folder_full_name, "Sent") == 0)
		return "sentitems";
	if (g_ascii_strcasecmp (folder_full_name, "Drafts") == 0)
		return "drafts";
	if (g_ascii_strcasecmp (folder_full_name, "Deleted Items") == 0 ||
	    g_ascii_strcasecmp (folder_full_name, "Trash") == 0)
		return "deleteditems";
	if (g_ascii_strcasecmp (folder_full_name, "Junk Email") == 0 ||
	    g_ascii_strcasecmp (folder_full_name, "Junk") == 0)
		return "junkemail";

	return NULL;
}

static gchar *
rest_id_to_owa_id (const gchar *id)
{
	gchar *out;
	gchar *p;

	if (!id)
		return NULL;

	out = g_strdup (id);
	for (p = out; *p; p++) {
		if (*p == '-')
			*p = '+';
		else if (*p == '_')
			*p = '/';
	}
	return out;
}

static gchar *
build_owa_url (const gchar *folder_full_name,
               const gchar *conversation_id,
               const gchar *parent_folder_id)
{
	const gchar *known_seg;
	gchar *folder_seg = NULL;
	gchar *conv_esc;
	gchar *url;

	known_seg = well_known_folder_segment (folder_full_name);
	if (known_seg) {
		folder_seg = g_strdup (known_seg);
	} else if (parent_folder_id && *parent_folder_id) {
		folder_seg = g_uri_escape_string (parent_folder_id, NULL, FALSE);
	} else {
		folder_seg = g_strdup ("inbox");
	}

	conv_esc = g_uri_escape_string (conversation_id, NULL, FALSE);
	url = g_strdup_printf ("%s/%s/id/%s", OWA_BASE_URL, folder_seg, conv_esc);

	g_free (folder_seg);
	g_free (conv_esc);
	return url;
}

static gchar *
extract_ews_hosturl (ESource *source)
{
	gchar *raw;
	GKeyFile *kf;
	gchar *hosturl = NULL;

	raw = e_source_to_string (source, NULL);
	if (!raw)
		return g_strdup (EWS_DEFAULT_URL);

	kf = g_key_file_new ();
	if (g_key_file_load_from_data (kf, raw, -1, G_KEY_FILE_NONE, NULL)) {
		hosturl = g_key_file_get_string (kf, "Ews Backend", "Hosturl", NULL);
		if (hosturl)
			g_strstrip (hosturl);
	}
	g_key_file_unref (kf);
	g_free (raw);

	if (!hosturl || !*hosturl) {
		g_free (hosturl);
		return g_strdup (EWS_DEFAULT_URL);
	}
	return hosturl;
}

static void
find_xml_ids_recursive (xmlNode *node,
                        gchar **out_conv_id,
                        gchar **out_parent_folder_id)
{
	xmlNode *cur;

	for (cur = node; cur != NULL; cur = cur->next) {
		if (cur->type == XML_ELEMENT_NODE && cur->name) {
			if (!*out_conv_id && xmlStrcmp (cur->name, (const xmlChar *) "ConversationId") == 0) {
				xmlChar *val = xmlGetProp (cur, (const xmlChar *) "Id");
				if (val) {
					*out_conv_id = g_strdup ((const gchar *) val);
					xmlFree (val);
				}
			} else if (!*out_parent_folder_id && xmlStrcmp (cur->name, (const xmlChar *) "ParentFolderId") == 0) {
				xmlChar *val = xmlGetProp (cur, (const xmlChar *) "Id");
				if (val) {
					*out_parent_folder_id = g_strdup ((const gchar *) val);
					xmlFree (val);
				}
			}
		}
		if (*out_conv_id && *out_parent_folder_id)
			return;
		if (cur->children)
			find_xml_ids_recursive (cur->children, out_conv_id, out_parent_folder_id);
	}
}

static void
on_http_response (GObject *source_object,
                  GAsyncResult *res,
                  gpointer user_data)
{
	SoupSession *session = SOUP_SESSION (source_object);
	GTask *task = G_TASK (user_data);
	ECopilotResolver *self = g_task_get_source_object (task);
	ResolveData *data = g_task_get_task_data (task);
	GBytes *bytes;
	GError *error = NULL;
	gconstpointer raw_ptr;
	gsize raw_len = 0;
	gchar *conv_id = NULL;
	gchar *parent_folder_id = NULL;
	gchar *url = NULL;

	bytes = soup_session_send_and_read_finish (session, res, &error);
	if (!bytes) {
		g_task_return_error (task, error);
		g_object_unref (task);
		return;
	}

	raw_ptr = g_bytes_get_data (bytes, &raw_len);

	if (data->backend == E_COPILOT_BACKEND_EWS) {
		xmlDocPtr doc = xmlReadMemory (raw_ptr, (int) raw_len, "ews.xml", NULL,
		                               XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING);
		if (!doc) {
			g_bytes_unref (bytes);
			g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
			                         "Failed to parse EWS GetItem XML response.");
			g_object_unref (task);
			return;
		}
		find_xml_ids_recursive (xmlDocGetRootElement (doc), &conv_id, &parent_folder_id);
		xmlFreeDoc (doc);
	} else {
		JsonParser *parser = json_parser_new ();
		if (!json_parser_load_from_data (parser, raw_ptr, (gssize) raw_len, &error)) {
			g_object_unref (parser);
			g_bytes_unref (bytes);
			g_task_return_error (task, error);
			g_object_unref (task);
			return;
		}
		JsonNode *root = json_parser_get_root (parser);
		if (root && JSON_NODE_HOLDS_OBJECT (root)) {
			JsonObject *obj = json_node_get_object (root);
			if (json_object_has_member (obj, "conversationId")) {
				const gchar *cid = json_object_get_string_member (obj, "conversationId");
				conv_id = rest_id_to_owa_id (cid);
			}
			if (json_object_has_member (obj, "parentFolderId")) {
				const gchar *pfid = json_object_get_string_member (obj, "parentFolderId");
				parent_folder_id = rest_id_to_owa_id (pfid);
			}
		}
		g_object_unref (parser);
	}

	g_bytes_unref (bytes);

	if (!conv_id || !*conv_id) {
		g_free (conv_id);
		g_free (parent_folder_id);
		g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
		                         "Could not resolve Exchange ConversationId for this message.");
		g_object_unref (task);
		return;
	}

	url = build_owa_url (data->folder_name, conv_id, parent_folder_id);
	g_free (conv_id);
	g_free (parent_folder_id);

	if (g_hash_table_size (self->url_cache) >= CACHE_MAX_ITEMS)
		g_hash_table_remove_all (self->url_cache);
	g_hash_table_insert (self->url_cache, g_strdup (data->cache_key), g_strdup (url));

	g_task_return_pointer (task, url, g_free);
	g_object_unref (task);
}

static void
on_oauth2_token_ready (GObject *source_object,
                       GAsyncResult *res,
                       gpointer user_data)
{
	ESource *oauth_source = E_SOURCE (source_object);
	GTask *task = G_TASK (user_data);
	ECopilotResolver *self = g_task_get_source_object (task);
	ResolveData *data = g_task_get_task_data (task);
	gchar *access_token = NULL;
	gint expires_in = 0;
	GError *error = NULL;
	SoupMessage *msg = NULL;
	SoupMessageHeaders *headers;
	gchar *auth_header;

	if (!e_source_get_oauth2_access_token_finish (oauth_source, res, &access_token, &expires_in, &error)) {
		g_task_return_error (task, error);
		g_object_unref (task);
		return;
	}

	if (data->backend == E_COPILOT_BACKEND_EWS) {
		gchar *escaped_uid = g_markup_escape_text (data->message_uid, -1);
		gchar *soap = g_strdup_printf (
			"<?xml version=\"1.0\" encoding=\"utf-8\"?>"
			"<soap:Envelope xmlns:soap=\"http://schemas.xmlsoap.org/soap/envelope/\""
			" xmlns:t=\"http://schemas.microsoft.com/exchange/services/2006/types\""
			" xmlns:m=\"http://schemas.microsoft.com/exchange/services/2006/messages\">"
			"<soap:Header><t:RequestServerVersion Version=\"Exchange2013_SP1\"/></soap:Header>"
			"<soap:Body>"
			"<m:GetItem>"
			"<m:ItemShape>"
			"<t:BaseShape>IdOnly</t:BaseShape>"
			"<t:AdditionalProperties>"
			"<t:FieldURI FieldURI=\"item:ConversationId\"/>"
			"<t:FieldURI FieldURI=\"item:ParentFolderId\"/>"
			"</t:AdditionalProperties>"
			"</m:ItemShape>"
			"<m:ItemIds><t:ItemId Id=\"%s\"/></m:ItemIds>"
			"</m:GetItem>"
			"</soap:Body>"
			"</soap:Envelope>",
			escaped_uid);
		g_free (escaped_uid);

		msg = soup_message_new (SOUP_METHOD_POST, data->ews_url);
		GBytes *body = g_bytes_new_take (soap, strlen (soap));
		soup_message_set_request_body_from_bytes (msg, "text/xml; charset=utf-8", body);
		g_bytes_unref (body);
	} else {
		gchar *uid_esc = g_uri_escape_string (data->message_uid, NULL, FALSE);
		gchar *graph_url = g_strdup_printf (
			"https://graph.microsoft.com/v1.0/me/messages/%s?$select=conversationId,parentFolderId",
			uid_esc);
		g_free (uid_esc);
		msg = soup_message_new (SOUP_METHOD_GET, graph_url);
		g_free (graph_url);
	}

	headers = soup_message_get_request_headers (msg);
	auth_header = g_strdup_printf ("Bearer %s", access_token);
	soup_message_headers_replace (headers, "Authorization", auth_header);
	g_free (auth_header);
	g_free (access_token);

	soup_session_send_and_read_async (self->soup_session,
	                                  msg,
	                                  G_PRIORITY_DEFAULT,
	                                  g_task_get_cancellable (task),
	                                  on_http_response,
	                                  task);
	g_object_unref (msg);
}

void
e_copilot_resolver_resolve_async (ECopilotResolver *self,
                                  CamelFolder *folder,
                                  const gchar *message_uid,
                                  GCancellable *cancellable,
                                  GAsyncReadyCallback callback,
                                  gpointer user_data)
{
	GTask *task;
	ECopilotBackendType backend;
	CamelStore *store;
	const gchar *store_uid;
	const gchar *folder_name;
	gchar *cache_key;
	const gchar *cached_url;
	ESource *mail_source = NULL;
	ESource *oauth_source = NULL;
	const gchar *parent_uid;
	ResolveData *data;

	g_return_if_fail (E_IS_COPILOT_RESOLVER (self));
	g_return_if_fail (CAMEL_IS_FOLDER (folder));
	g_return_if_fail (message_uid != NULL && *message_uid != '\0');

	task = g_task_new (self, cancellable, callback, user_data);

	backend = e_copilot_resolver_get_folder_backend (folder);
	if (backend == E_COPILOT_BACKEND_UNSUPPORTED) {
		g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
		                         "Copilot pane is only available for Microsoft 365 / Exchange accounts.");
		g_object_unref (task);
		return;
	}

	store = camel_folder_get_parent_store (folder);
	store_uid = camel_service_get_uid (CAMEL_SERVICE (store));
	folder_name = camel_folder_get_full_name (folder);

	cache_key = g_strdup_printf ("%s::%s::%s",
	                             store_uid ? store_uid : "",
	                             folder_name ? folder_name : "",
	                             message_uid);
	cached_url = g_hash_table_lookup (self->url_cache, cache_key);
	if (cached_url) {
		g_free (cache_key);
		g_task_return_pointer (task, g_strdup (cached_url), g_free);
		g_object_unref (task);
		return;
	}

	mail_source = e_source_registry_ref_source (self->registry, store_uid);
	if (!mail_source) {
		g_free (cache_key);
		g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
		                         "Evolution account source not found for store '%s'.",
		                         store_uid ? store_uid : "(null)");
		g_object_unref (task);
		return;
	}

	parent_uid = e_source_get_parent (mail_source);
	if (parent_uid && *parent_uid) {
		oauth_source = e_source_registry_ref_source (self->registry, parent_uid);
	}
	if (!oauth_source) {
		oauth_source = g_object_ref (mail_source);
	}
	g_object_unref (mail_source);

	data = g_new0 (ResolveData, 1);
	data->backend = backend;
	data->cache_key = cache_key;
	data->folder_name = g_strdup (folder_name ? folder_name : "Inbox");
	data->message_uid = g_strdup (message_uid);
	if (backend == E_COPILOT_BACKEND_EWS) {
		data->ews_url = extract_ews_hosturl (oauth_source);
	}
	g_task_set_task_data (task, data, (GDestroyNotify) resolve_data_free);

	e_source_get_oauth2_access_token (oauth_source,
	                                  cancellable,
	                                  on_oauth2_token_ready,
	                                  task);
	g_object_unref (oauth_source);
}

gchar *
e_copilot_resolver_resolve_finish (ECopilotResolver *self,
                                   GAsyncResult *result,
                                   GError **error)
{
	g_return_val_if_fail (E_IS_COPILOT_RESOLVER (self), NULL);
	g_return_val_if_fail (g_task_is_valid (result, self), NULL);

	return g_task_propagate_pointer (G_TASK (result), error);
}
