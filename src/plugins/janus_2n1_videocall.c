/*!
 * \file   janus_2n1_videocall.c
 * \author OpenAI
 * \copyright GNU General Public License v3
 * \brief  Janus 2N-to-1 fanout signaling-only video call plugin
 * \details One caller can invite multiple callees at the same time. As soon as
 * one callee accepts, all remaining pending invitations are cancelled.
 */

#include "plugin.h"

#include <jansson.h>
#include <string.h>

#include "../debug.h"

/* Plugin information */
#define JANUS_2N1_VIDEOCALL_VERSION         1
#define JANUS_2N1_VIDEOCALL_VERSION_STRING  "0.0.1"
#define JANUS_2N1_VIDEOCALL_DESCRIPTION     "Fanout signaling-only N-target video call plugin for Janus."
#define JANUS_2N1_VIDEOCALL_NAME            "JANUS 2N1 VideoCall plugin"
#define JANUS_2N1_VIDEOCALL_AUTHOR          "OpenAI"
#define JANUS_2N1_VIDEOCALL_PACKAGE         "janus.plugin.2n1_videocall"

/* Error codes */
#define JANUS_2N1_VIDEOCALL_ERROR_UNKNOWN_ERROR       499
#define JANUS_2N1_VIDEOCALL_ERROR_NO_MESSAGE          470
#define JANUS_2N1_VIDEOCALL_ERROR_INVALID_JSON        471
#define JANUS_2N1_VIDEOCALL_ERROR_INVALID_REQUEST     472
#define JANUS_2N1_VIDEOCALL_ERROR_REGISTER_FIRST      473
#define JANUS_2N1_VIDEOCALL_ERROR_INVALID_ELEMENT     474
#define JANUS_2N1_VIDEOCALL_ERROR_MISSING_ELEMENT     475
#define JANUS_2N1_VIDEOCALL_ERROR_USERNAME_TAKEN      476
#define JANUS_2N1_VIDEOCALL_ERROR_ALREADY_REGISTERED  477
#define JANUS_2N1_VIDEOCALL_ERROR_NO_SUCH_USERNAME    478
#define JANUS_2N1_VIDEOCALL_ERROR_ALREADY_IN_CALL     480
#define JANUS_2N1_VIDEOCALL_ERROR_NO_CALL             481
#define JANUS_2N1_VIDEOCALL_ERROR_MISSING_SDP         482
#define JANUS_2N1_VIDEOCALL_ERROR_INVALID_SDP         483

janus_plugin *create(void);
int janus_2n1_videocall_init(janus_callbacks *callback, const char *config_path);
void janus_2n1_videocall_destroy(void);
int janus_2n1_videocall_get_api_compatibility(void);
int janus_2n1_videocall_get_version(void);
const char *janus_2n1_videocall_get_version_string(void);
const char *janus_2n1_videocall_get_description(void);
const char *janus_2n1_videocall_get_name(void);
const char *janus_2n1_videocall_get_author(void);
const char *janus_2n1_videocall_get_package(void);
void janus_2n1_videocall_create_session(janus_plugin_session *handle, int *error);
struct janus_plugin_result *janus_2n1_videocall_handle_message(janus_plugin_session *handle, char *transaction, json_t *message, json_t *jsep);
void janus_2n1_videocall_setup_media(janus_plugin_session *handle);
void janus_2n1_videocall_hangup_media(janus_plugin_session *handle);
void janus_2n1_videocall_destroy_session(janus_plugin_session *handle, int *error);
json_t *janus_2n1_videocall_query_session(janus_plugin_session *handle);

static janus_plugin janus_2n1_videocall_plugin =
	JANUS_PLUGIN_INIT(
		.init = janus_2n1_videocall_init,
		.destroy = janus_2n1_videocall_destroy,
		.get_api_compatibility = janus_2n1_videocall_get_api_compatibility,
		.get_version = janus_2n1_videocall_get_version,
		.get_version_string = janus_2n1_videocall_get_version_string,
		.get_description = janus_2n1_videocall_get_description,
		.get_name = janus_2n1_videocall_get_name,
		.get_author = janus_2n1_videocall_get_author,
		.get_package = janus_2n1_videocall_get_package,
		.create_session = janus_2n1_videocall_create_session,
		.handle_message = janus_2n1_videocall_handle_message,
		.setup_media = janus_2n1_videocall_setup_media,
		.hangup_media = janus_2n1_videocall_hangup_media,
		.destroy_session = janus_2n1_videocall_destroy_session,
		.query_session = janus_2n1_videocall_query_session,
	);

typedef enum janus_2n1_videocall_status {
	JANUS_2N1_VIDEOCALL_STATUS_NONE = 0,
	JANUS_2N1_VIDEOCALL_STATUS_IDLE,
	JANUS_2N1_VIDEOCALL_STATUS_CALLING,
	JANUS_2N1_VIDEOCALL_STATUS_RINGING,
	JANUS_2N1_VIDEOCALL_STATUS_INCALL,
} janus_2n1_videocall_status;

typedef struct janus_2n1_videocall_user janus_2n1_videocall_user;

typedef struct janus_2n1_videocall_invite {
	janus_2n1_videocall_user *caller;
	janus_2n1_videocall_user *callee;
} janus_2n1_videocall_invite;

struct janus_2n1_videocall_user {
	gchar *username;
	janus_plugin_session *session;
	janus_2n1_videocall_status status;
	struct janus_2n1_videocall_user *active_peer;
	GList *outgoing_invites;
	GList *incoming_invites;
};

typedef struct janus_2n1_videocall_session {
	janus_plugin_session *handle;
	janus_2n1_videocall_user *user;
	volatile gint destroyed;
} janus_2n1_videocall_session;

typedef struct janus_2n1_videocall_notification {
	janus_plugin_session *handle;
	char *transaction;
	json_t *event;
	json_t *jsep;
	gboolean close_pc;
} janus_2n1_videocall_notification;

static volatile gint initialized = 0, stopping = 0;
static janus_callbacks *gateway = NULL;
static GMutex users_mutex;
static GHashTable *users = NULL;


static gboolean janus_2n1_videocall_session_is_usable(janus_plugin_session *handle) {
	return handle != NULL && !g_atomic_int_get(&handle->stopped) && handle->plugin_handle != NULL;
}

static const char *janus_2n1_videocall_status_to_string(janus_2n1_videocall_status status) {
	switch(status) {
		case JANUS_2N1_VIDEOCALL_STATUS_IDLE:
			return "idle";
		case JANUS_2N1_VIDEOCALL_STATUS_CALLING:
			return "calling";
		case JANUS_2N1_VIDEOCALL_STATUS_RINGING:
			return "ringing";
		case JANUS_2N1_VIDEOCALL_STATUS_INCALL:
			return "incall";
		case JANUS_2N1_VIDEOCALL_STATUS_NONE:
		default:
			return "unregistered";
	}
}

static void janus_2n1_videocall_refresh_user_state_locked(janus_2n1_videocall_user *user) {
	if(user == NULL)
		return;
	if(user->active_peer != NULL) {
		user->status = JANUS_2N1_VIDEOCALL_STATUS_INCALL;
	} else if(user->incoming_invites != NULL) {
		user->status = JANUS_2N1_VIDEOCALL_STATUS_RINGING;
	} else if(user->outgoing_invites != NULL) {
		user->status = JANUS_2N1_VIDEOCALL_STATUS_CALLING;
	} else {
		user->status = JANUS_2N1_VIDEOCALL_STATUS_IDLE;
	}
}

static char *janus_2n1_videocall_normalize_username(const char *username) {
	char *normalized = NULL;
	if(username == NULL)
		return NULL;
	normalized = g_strdup(username);
	if(normalized == NULL)
		return NULL;
	g_strstrip(normalized);
	if(*normalized == '\0') {
		g_free(normalized);
		return NULL;
	}
	return normalized;
}

static json_t *janus_2n1_videocall_new_event(const char *event_name) {
	json_t *event = json_object();
	json_object_set_new(event, "2n1_videocall", json_string("event"));
	if(event_name != NULL) {
		json_t *result = json_object();
		json_object_set_new(result, "event", json_string(event_name));
		json_object_set_new(event, "result", result);
	}
	return event;
}

static json_t *janus_2n1_videocall_new_error(int error_code, const char *error) {
	json_t *event = janus_2n1_videocall_new_event(NULL);
	json_object_set_new(event, "error_code", json_integer(error_code));
	json_object_set_new(event, "error", json_string(error ? error : "Unknown error"));
	return event;
}

static json_t *janus_2n1_videocall_result_object(json_t *event) {
	return event ? json_object_get(event, "result") : NULL;
}

static int janus_2n1_videocall_push_event(janus_plugin_session *handle, char *transaction, json_t *event, json_t *jsep) {
	if(!janus_2n1_videocall_session_is_usable(handle) || gateway == NULL || event == NULL)
		return -1;
	return gateway->push_event(handle, &janus_2n1_videocall_plugin, transaction, event, jsep);
}

static gboolean janus_2n1_videocall_validate_jsep(json_t *jsep, const char *expected_type, char *error, size_t error_len) {
	const char *type = NULL;
	const char *sdp = NULL;
	if(jsep == NULL) {
		g_snprintf(error, error_len, "Missing JSEP");
		return FALSE;
	}
	if(!json_is_object(jsep)) {
		g_snprintf(error, error_len, "JSEP must be a JSON object");
		return FALSE;
	}
	type = json_string_value(json_object_get(jsep, "type"));
	sdp = json_string_value(json_object_get(jsep, "sdp"));
	if(type == NULL || sdp == NULL || *sdp == '\0') {
		g_snprintf(error, error_len, "JSEP must contain string fields 'type' and 'sdp'");
		return FALSE;
	}
	if(expected_type != NULL && strcasecmp(type, expected_type)) {
		g_snprintf(error, error_len, "Expected a JSEP %s, got %s", expected_type, type);
		return FALSE;
	}
	if(expected_type == NULL && strcasecmp(type, "offer") && strcasecmp(type, "answer")) {
		g_snprintf(error, error_len, "JSEP type must be 'offer' or 'answer'");
		return FALSE;
	}
	return TRUE;
}

static void janus_2n1_videocall_user_destroy(gpointer data) {
	janus_2n1_videocall_user *user = data;
	if(user == NULL)
		return;
	g_free(user->username);
	g_list_free(user->outgoing_invites);
	g_list_free(user->incoming_invites);
	g_free(user);
}

static void janus_2n1_videocall_add_notification(GList **notifications, janus_plugin_session *handle,
		const char *transaction, json_t *event, json_t *jsep, gboolean close_pc) {
	janus_2n1_videocall_notification *notification = NULL;
	if(notifications == NULL || handle == NULL || event == NULL)
		return;
	notification = g_malloc0(sizeof(janus_2n1_videocall_notification));
	notification->handle = handle;
	notification->transaction = transaction ? g_strdup(transaction) : NULL;
	notification->event = event;
	notification->jsep = jsep;
	notification->close_pc = close_pc;
	*notifications = g_list_append(*notifications, notification);
}

static void janus_2n1_videocall_process_notifications(GList *notifications) {
	GList *item = notifications;
	while(item != NULL) {
		janus_2n1_videocall_notification *notification = item->data;
		if(notification != NULL) {
			janus_2n1_videocall_push_event(notification->handle, notification->transaction, notification->event, notification->jsep);
			if(notification->close_pc && gateway != NULL && notification->handle != NULL)
				gateway->close_pc(notification->handle);
			g_free(notification->transaction);
			if(notification->event != NULL)
				json_decref(notification->event);
			if(notification->jsep != NULL)
				json_decref(notification->jsep);
			g_free(notification);
		}
		item = item->next;
	}
	g_list_free(notifications);
}

static void janus_2n1_videocall_notify_hangup_locked(janus_2n1_videocall_user *target, const char *username,
		const char *reason, GList **notifications, gboolean close_pc) {
	json_t *event = NULL;
	json_t *result = NULL;
	if(target == NULL || !janus_2n1_videocall_session_is_usable(target->session))
		return;
	event = janus_2n1_videocall_new_event("hangup");
	result = janus_2n1_videocall_result_object(event);
	if(username != NULL)
		json_object_set_new(result, "username", json_string(username));
	json_object_set_new(result, "reason", json_string(reason ? reason : "Call terminated"));
	janus_2n1_videocall_add_notification(notifications, target->session, NULL, event, NULL, close_pc);
}

static janus_2n1_videocall_invite *janus_2n1_videocall_find_outgoing_invite_locked(janus_2n1_videocall_user *caller, const char *callee_username) {
	GList *item = NULL;
	if(caller == NULL || callee_username == NULL)
		return NULL;
	for(item = caller->outgoing_invites; item != NULL; item = item->next) {
		janus_2n1_videocall_invite *invite = item->data;
		if(invite != NULL && invite->callee != NULL && !g_strcmp0(invite->callee->username, callee_username))
			return invite;
	}
	return NULL;
}

static janus_2n1_videocall_invite *janus_2n1_videocall_find_incoming_invite_locked(janus_2n1_videocall_user *callee, const char *caller_username) {
	GList *item = NULL;
	if(callee == NULL || caller_username == NULL)
		return NULL;
	for(item = callee->incoming_invites; item != NULL; item = item->next) {
		janus_2n1_videocall_invite *invite = item->data;
		if(invite != NULL && invite->caller != NULL && !g_strcmp0(invite->caller->username, caller_username))
			return invite;
	}
	return NULL;
}

static void janus_2n1_videocall_remove_invite_locked(janus_2n1_videocall_invite *invite) {
	if(invite == NULL)
		return;
	if(invite->caller != NULL)
		invite->caller->outgoing_invites = g_list_remove(invite->caller->outgoing_invites, invite);
	if(invite->callee != NULL)
		invite->callee->incoming_invites = g_list_remove(invite->callee->incoming_invites, invite);
	g_free(invite);
}

static json_t *janus_2n1_videocall_build_username_array_from_ptr_array(GPtrArray *targets) {
	guint i = 0;
	json_t *array = json_array();
	if(targets == NULL)
		return array;
	for(i = 0; i < targets->len; i++) {
		const char *username = g_ptr_array_index(targets, i);
		if(username != NULL)
			json_array_append_new(array, json_string(username));
	}
	return array;
}

static json_t *janus_2n1_videocall_build_invite_array_locked(GList *invites, gboolean outgoing) {
	GList *item = NULL;
	json_t *array = json_array();
	for(item = invites; item != NULL; item = item->next) {
		janus_2n1_videocall_invite *invite = item->data;
		json_t *entry = NULL;
		if(invite == NULL)
			continue;
		entry = json_object();
		if(outgoing && invite->callee != NULL)
			json_object_set_new(entry, "username", json_string(invite->callee->username));
		if(!outgoing && invite->caller != NULL)
			json_object_set_new(entry, "username", json_string(invite->caller->username));
		json_array_append_new(array, entry);
	}
	return array;
}

static json_t *janus_2n1_videocall_build_user_list_locked(void) {
	GHashTableIter iter;
	gpointer key = NULL, value = NULL;
	json_t *list = json_array();
	g_hash_table_iter_init(&iter, users);
	while(g_hash_table_iter_next(&iter, &key, &value)) {
		janus_2n1_videocall_user *user = value;
		json_t *entry = NULL;
		if(user == NULL || user->username == NULL)
			continue;
		entry = json_object();
		json_object_set_new(entry, "username", json_string(user->username));
		json_object_set_new(entry, "status", json_string(janus_2n1_videocall_status_to_string(user->status)));
		json_object_set_new(entry, "outgoing_count", json_integer(g_list_length(user->outgoing_invites)));
		json_object_set_new(entry, "incoming_count", json_integer(g_list_length(user->incoming_invites)));
		json_array_append_new(list, entry);
	}
	return list;
}

janus_plugin *create(void) {
	JANUS_LOG(LOG_VERB, "%s created!\n", JANUS_2N1_VIDEOCALL_NAME);
	return &janus_2n1_videocall_plugin;
}

int janus_2n1_videocall_init(janus_callbacks *callback, const char *config_path) {
	(void)config_path;
	if(g_atomic_int_get(&stopping) || callback == NULL)
		return -1;
	gateway = callback;
	g_mutex_init(&users_mutex);
	users = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, janus_2n1_videocall_user_destroy);
	g_atomic_int_set(&initialized, 1);
	JANUS_LOG(LOG_INFO, "%s initialized\n", JANUS_2N1_VIDEOCALL_NAME);
	return 0;
}

void janus_2n1_videocall_destroy(void) {
	if(!g_atomic_int_get(&initialized))
		return;
	g_atomic_int_set(&stopping, 1);
	g_mutex_lock(&users_mutex);
	if(users != NULL)
		g_hash_table_destroy(users);
	users = NULL;
	g_mutex_unlock(&users_mutex);
	g_mutex_clear(&users_mutex);
	gateway = NULL;
	g_atomic_int_set(&initialized, 0);
	g_atomic_int_set(&stopping, 0);
	JANUS_LOG(LOG_INFO, "%s destroyed\n", JANUS_2N1_VIDEOCALL_NAME);
}

int janus_2n1_videocall_get_api_compatibility(void) {
	return JANUS_PLUGIN_API_VERSION;
}

int janus_2n1_videocall_get_version(void) {
	return JANUS_2N1_VIDEOCALL_VERSION;
}

const char *janus_2n1_videocall_get_version_string(void) {
	return JANUS_2N1_VIDEOCALL_VERSION_STRING;
}

const char *janus_2n1_videocall_get_description(void) {
	return JANUS_2N1_VIDEOCALL_DESCRIPTION;
}

const char *janus_2n1_videocall_get_name(void) {
	return JANUS_2N1_VIDEOCALL_NAME;
}

const char *janus_2n1_videocall_get_author(void) {
	return JANUS_2N1_VIDEOCALL_AUTHOR;
}

const char *janus_2n1_videocall_get_package(void) {
	return JANUS_2N1_VIDEOCALL_PACKAGE;
}

void janus_2n1_videocall_create_session(janus_plugin_session *handle, int *error) {
	janus_2n1_videocall_session *session = NULL;
	if(error != NULL)
		*error = 0;
	if(handle == NULL) {
		if(error != NULL)
			*error = -1;
		return;
	}
	session = g_malloc0(sizeof(janus_2n1_videocall_session));
	session->handle = handle;
	g_atomic_int_set(&session->destroyed, 0);
	handle->plugin_handle = session;
}

static void janus_2n1_videocall_cleanup_user_locked(janus_2n1_videocall_user *user, GList **notifications) {
	GList *snapshot = NULL, *item = NULL;
	if(user == NULL)
		return;
	if(user->active_peer != NULL) {
		janus_2n1_videocall_user *peer = user->active_peer;
		user->active_peer = NULL;
		if(peer->active_peer == user)
			peer->active_peer = NULL;
		janus_2n1_videocall_refresh_user_state_locked(peer);
		janus_2n1_videocall_notify_hangup_locked(peer, user->username, "Peer disconnected", notifications, TRUE);
	}
	if(user->outgoing_invites != NULL) {
		snapshot = g_list_copy(user->outgoing_invites);
		for(item = snapshot; item != NULL; item = item->next) {
			janus_2n1_videocall_invite *invite = item->data;
			if(invite == NULL)
				continue;
			janus_2n1_videocall_notify_hangup_locked(invite->callee, user->username, "Caller disconnected", notifications, FALSE);
			janus_2n1_videocall_remove_invite_locked(invite);
		}
		g_list_free(snapshot);
	}
	if(user->incoming_invites != NULL) {
		snapshot = g_list_copy(user->incoming_invites);
		for(item = snapshot; item != NULL; item = item->next) {
			janus_2n1_videocall_invite *invite = item->data;
			if(invite == NULL)
				continue;
			janus_2n1_videocall_notify_hangup_locked(invite->caller, user->username, "Callee disconnected", notifications, FALSE);
			janus_2n1_videocall_remove_invite_locked(invite);
		}
		g_list_free(snapshot);
	}
	janus_2n1_videocall_refresh_user_state_locked(user);
}

void janus_2n1_videocall_destroy_session(janus_plugin_session *handle, int *error) {
	janus_2n1_videocall_session *session = NULL;
	GList *notifications = NULL;
	if(error != NULL)
		*error = 0;
	if(handle == NULL) {
		if(error != NULL)
			*error = -1;
		return;
	}
	session = (janus_2n1_videocall_session *)handle->plugin_handle;
	if(session == NULL) {
		if(error != NULL)
			*error = -2;
		return;
	}
	if(!g_atomic_int_compare_and_exchange(&session->destroyed, 0, 1))
		return;
	g_mutex_lock(&users_mutex);
	if(session->user != NULL) {
		janus_2n1_videocall_cleanup_user_locked(session->user, &notifications);
		g_hash_table_remove(users, session->user->username);
		session->user = NULL;
	}
	g_mutex_unlock(&users_mutex);
	handle->plugin_handle = NULL;
	g_free(session);
	janus_2n1_videocall_process_notifications(notifications);
}

json_t *janus_2n1_videocall_query_session(janus_plugin_session *handle) {
	janus_2n1_videocall_session *session = NULL;
	json_t *info = NULL;
	if(g_atomic_int_get(&stopping) || !g_atomic_int_get(&initialized) || handle == NULL)
		return NULL;
	session = (janus_2n1_videocall_session *)handle->plugin_handle;
	if(session == NULL)
		return NULL;
	info = json_object();
	g_mutex_lock(&users_mutex);
	if(session->user == NULL) {
		json_object_set_new(info, "registered", json_false());
		json_object_set_new(info, "state", json_string("unregistered"));
	} else {
		json_object_set_new(info, "registered", json_true());
		json_object_set_new(info, "username", json_string(session->user->username));
		json_object_set_new(info, "state", json_string(janus_2n1_videocall_status_to_string(session->user->status)));
		if(session->user->active_peer != NULL)
			json_object_set_new(info, "peer", json_string(session->user->active_peer->username));
		json_object_set_new(info, "outgoing", janus_2n1_videocall_build_invite_array_locked(session->user->outgoing_invites, TRUE));
		json_object_set_new(info, "incoming", janus_2n1_videocall_build_invite_array_locked(session->user->incoming_invites, FALSE));
	}
	g_mutex_unlock(&users_mutex);
	return info;
}

void janus_2n1_videocall_setup_media(janus_plugin_session *handle) {
	JANUS_LOG(LOG_VERB, "[%s-%p] setup_media invoked, ignored in signaling-only plugin\n",
		JANUS_2N1_VIDEOCALL_PACKAGE, handle);
}

void janus_2n1_videocall_hangup_media(janus_plugin_session *handle) {
	janus_2n1_videocall_session *session = NULL;
	GList *notifications = NULL;
	if(g_atomic_int_get(&stopping) || !g_atomic_int_get(&initialized) || handle == NULL)
		return;
	session = (janus_2n1_videocall_session *)handle->plugin_handle;
	if(session == NULL || session->user == NULL || session->user->active_peer == NULL)
		return;
	g_mutex_lock(&users_mutex);
	if(session->user->active_peer != NULL) {
		janus_2n1_videocall_user *peer = session->user->active_peer;
		session->user->active_peer = NULL;
		if(peer->active_peer == session->user)
			peer->active_peer = NULL;
		janus_2n1_videocall_refresh_user_state_locked(session->user);
		janus_2n1_videocall_refresh_user_state_locked(peer);
		janus_2n1_videocall_notify_hangup_locked(peer, session->user->username, "Remote WebRTC hangup", &notifications, TRUE);
	}
	g_mutex_unlock(&users_mutex);
	janus_2n1_videocall_process_notifications(notifications);
}

struct janus_plugin_result *janus_2n1_videocall_handle_message(janus_plugin_session *handle, char *transaction, json_t *message, json_t *jsep) {
	janus_2n1_videocall_session *session = NULL;
	const char *request = NULL;
	json_t *reply = NULL;
	GList *notifications = NULL;
	char *normalized_username = NULL;
	char *normalized_peer_username = NULL;
	char error_cause[512];

	if(g_atomic_int_get(&stopping) || !g_atomic_int_get(&initialized))
		return janus_plugin_result_new(JANUS_PLUGIN_ERROR, g_atomic_int_get(&stopping) ? "Shutting down" : "Plugin not initialized", NULL);
	session = (janus_2n1_videocall_session *)handle->plugin_handle;
	if(handle == NULL || session == NULL || g_atomic_int_get(&session->destroyed))
		return janus_plugin_result_new(JANUS_PLUGIN_ERROR, "No session associated with this handle", NULL);
	if(message == NULL)
		reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_NO_MESSAGE, "No message");
	else if(!json_is_object(message))
		reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_INVALID_JSON, "JSON body must be an object");
	if(reply != NULL)
		goto done;

	request = json_string_value(json_object_get(message, "request"));
	if(request == NULL) {
		reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_MISSING_ELEMENT, "Missing mandatory element 'request'");
		goto done;
	}

	g_mutex_lock(&users_mutex);
	if(!strcasecmp(request, "list")) {
		reply = janus_2n1_videocall_new_event("list");
		json_object_set_new(janus_2n1_videocall_result_object(reply), "list", janus_2n1_videocall_build_user_list_locked());
	} else if(!strcasecmp(request, "register")) {
		const char *username = json_string_value(json_object_get(message, "username"));
		if(session->user != NULL) {
			reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_ALREADY_REGISTERED, "This session is already registered");
			goto unlock;
		}
		normalized_username = janus_2n1_videocall_normalize_username(username);
		if(normalized_username == NULL) {
			reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_MISSING_ELEMENT, "Missing or invalid 'username'");
			goto unlock;
		}
		if(g_hash_table_lookup(users, normalized_username) != NULL) {
			reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_USERNAME_TAKEN, "Username already taken");
			goto unlock;
		}
		session->user = g_malloc0(sizeof(janus_2n1_videocall_user));
		session->user->username = g_strdup(normalized_username);
		session->user->session = handle;
		janus_2n1_videocall_refresh_user_state_locked(session->user);
		g_hash_table_insert(users, session->user->username, session->user);
		reply = janus_2n1_videocall_new_event("registered");
		json_object_set_new(janus_2n1_videocall_result_object(reply), "username", json_string(session->user->username));
	} else if(!strcasecmp(request, "call")) {
		json_t *usernames = json_object_get(message, "usernames");
		json_t *single = json_object_get(message, "username");
		GPtrArray *targets = g_ptr_array_new_with_free_func(g_free);
		guint i = 0;
		if(session->user == NULL) {
			g_ptr_array_free(targets, TRUE);
			reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_REGISTER_FIRST, "Register before calling");
			goto unlock;
		}
		if(session->user->active_peer != NULL || session->user->outgoing_invites != NULL || session->user->incoming_invites != NULL) {
			g_ptr_array_free(targets, TRUE);
			reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_ALREADY_IN_CALL, "This user already has an active or pending call");
			goto unlock;
		}
		if(!janus_2n1_videocall_validate_jsep(jsep, "offer", error_cause, sizeof(error_cause))) {
			g_ptr_array_free(targets, TRUE);
			reply = janus_2n1_videocall_new_error(jsep == NULL ? JANUS_2N1_VIDEOCALL_ERROR_MISSING_SDP : JANUS_2N1_VIDEOCALL_ERROR_INVALID_SDP, error_cause);
			goto unlock;
		}
		if(usernames != NULL) {
			if(!json_is_array(usernames) || json_array_size(usernames) == 0) {
				g_ptr_array_free(targets, TRUE);
				reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_INVALID_ELEMENT, "'usernames' must be a non-empty array");
				goto unlock;
			}
			for(i = 0; i < json_array_size(usernames); i++) {
				char *target = janus_2n1_videocall_normalize_username(json_string_value(json_array_get(usernames, i)));
				guint j = 0;
				if(target == NULL) {
					g_ptr_array_free(targets, TRUE);
					reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_INVALID_ELEMENT, "All usernames in 'usernames' must be non-empty strings");
					goto unlock;
				}
				for(j = 0; j < targets->len; j++) {
					if(!g_strcmp0(target, g_ptr_array_index(targets, j))) {
						g_free(target);
						target = NULL;
						break;
					}
				}
				if(target != NULL)
					g_ptr_array_add(targets, target);
			}
		} else if(single != NULL) {
			char *target = janus_2n1_videocall_normalize_username(json_string_value(single));
			if(target == NULL) {
				g_ptr_array_free(targets, TRUE);
				reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_INVALID_ELEMENT, "Invalid 'username'");
				goto unlock;
			}
			g_ptr_array_add(targets, target);
		} else {
			g_ptr_array_free(targets, TRUE);
			reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_MISSING_ELEMENT, "Missing 'username' or 'usernames'");
			goto unlock;
		}
		if(targets->len == 0) {
			g_ptr_array_free(targets, TRUE);
			reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_MISSING_ELEMENT, "No valid targets specified");
			goto unlock;
		}
		for(i = 0; i < targets->len; i++) {
			const char *target_name = g_ptr_array_index(targets, i);
			janus_2n1_videocall_user *callee = NULL;
			if(!g_strcmp0(target_name, session->user->username)) {
				g_ptr_array_free(targets, TRUE);
				reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_INVALID_REQUEST, "You cannot call yourself");
				goto unlock;
			}
			callee = g_hash_table_lookup(users, target_name);
			if(callee == NULL || !janus_2n1_videocall_session_is_usable(callee->session)) {
				g_ptr_array_free(targets, TRUE);
				reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_NO_SUCH_USERNAME, "One or more targets do not exist");
				goto unlock;
			}
			if(callee->active_peer != NULL || callee->incoming_invites != NULL || callee->outgoing_invites != NULL) {
				g_ptr_array_free(targets, TRUE);
				reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_ALREADY_IN_CALL, "One or more targets are busy");
				goto unlock;
			}
		}
		for(i = 0; i < targets->len; i++) {
			janus_2n1_videocall_user *callee = g_hash_table_lookup(users, g_ptr_array_index(targets, i));
			janus_2n1_videocall_invite *invite = g_malloc0(sizeof(janus_2n1_videocall_invite));
			json_t *event = NULL;
			json_t *result = NULL;
			invite->caller = session->user;
			invite->callee = callee;
			session->user->outgoing_invites = g_list_append(session->user->outgoing_invites, invite);
			callee->incoming_invites = g_list_append(callee->incoming_invites, invite);
			janus_2n1_videocall_refresh_user_state_locked(callee);
			event = janus_2n1_videocall_new_event("incomingcall");
			result = janus_2n1_videocall_result_object(event);
			json_object_set_new(result, "username", json_string(session->user->username));
			json_object_set_new(result, "fanout_count", json_integer(targets->len));
			json_object_set_new(result, "targets", janus_2n1_videocall_build_username_array_from_ptr_array(targets));
			janus_2n1_videocall_add_notification(&notifications, callee->session, NULL, event, json_deep_copy(jsep), FALSE);
		}
		janus_2n1_videocall_refresh_user_state_locked(session->user);
		reply = janus_2n1_videocall_new_event("calling");
		json_object_set_new(janus_2n1_videocall_result_object(reply), "targets", janus_2n1_videocall_build_username_array_from_ptr_array(targets));
		json_object_set_new(janus_2n1_videocall_result_object(reply), "count", json_integer(targets->len));
		g_ptr_array_free(targets, TRUE);
	} else if(!strcasecmp(request, "accept")) {
		janus_2n1_videocall_invite *selected = NULL;
		janus_2n1_videocall_user *caller = NULL;
		GList *snapshot = NULL, *item = NULL;
		const char *caller_username = json_string_value(json_object_get(message, "username"));
		if(session->user == NULL) {
			reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_REGISTER_FIRST, "Register before accepting");
			goto unlock;
		}
		if(session->user->active_peer != NULL) {
			reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_ALREADY_IN_CALL, "Finish the current call before accepting another caller");
			goto unlock;
		}
		if(!janus_2n1_videocall_validate_jsep(jsep, "answer", error_cause, sizeof(error_cause))) {
			reply = janus_2n1_videocall_new_error(jsep == NULL ? JANUS_2N1_VIDEOCALL_ERROR_MISSING_SDP : JANUS_2N1_VIDEOCALL_ERROR_INVALID_SDP, error_cause);
			goto unlock;
		}
		normalized_peer_username = janus_2n1_videocall_normalize_username(caller_username);
		if(normalized_peer_username == NULL) {
			reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_MISSING_ELEMENT, "Missing or invalid 'username'");
			goto unlock;
		}
		selected = janus_2n1_videocall_find_incoming_invite_locked(session->user, normalized_peer_username);
		if(selected == NULL || selected->caller == NULL || !janus_2n1_videocall_session_is_usable(selected->caller->session)) {
			reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_NO_CALL, "No pending caller matches the provided username");
			goto unlock;
		}
		caller = selected->caller;
		session->user->active_peer = caller;
		caller->active_peer = session->user;
		janus_2n1_videocall_remove_invite_locked(selected);

		snapshot = g_list_copy(caller->outgoing_invites);
		for(item = snapshot; item != NULL; item = item->next) {
			janus_2n1_videocall_invite *invite = item->data;
			if(invite == NULL)
				continue;
			janus_2n1_videocall_notify_hangup_locked(invite->callee, caller->username, "Another callee answered first", &notifications, FALSE);
			janus_2n1_videocall_remove_invite_locked(invite);
		}
		g_list_free(snapshot);

		snapshot = g_list_copy(session->user->incoming_invites);
		for(item = snapshot; item != NULL; item = item->next) {
			janus_2n1_videocall_invite *invite = item->data;
			if(invite == NULL)
				continue;
			janus_2n1_videocall_notify_hangup_locked(invite->caller, session->user->username, "Callee answered another caller", &notifications, FALSE);
			janus_2n1_videocall_remove_invite_locked(invite);
		}
		g_list_free(snapshot);

		janus_2n1_videocall_refresh_user_state_locked(caller);
		janus_2n1_videocall_refresh_user_state_locked(session->user);

		reply = janus_2n1_videocall_new_event("accepted");
		json_object_set_new(janus_2n1_videocall_result_object(reply), "username", json_string(caller->username));
		{
			json_t *event = janus_2n1_videocall_new_event("accepted");
			json_t *result = janus_2n1_videocall_result_object(event);
			json_object_set_new(result, "username", json_string(session->user->username));
			janus_2n1_videocall_add_notification(&notifications, caller->session, NULL, event, json_deep_copy(jsep), FALSE);
		}
	} else if(!strcasecmp(request, "set")) {
		if(session->user == NULL) {
			reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_REGISTER_FIRST, "Register before updating a call");
			goto unlock;
		}
		if(session->user->active_peer == NULL || !janus_2n1_videocall_session_is_usable(session->user->active_peer->session)) {
			reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_NO_CALL, "No active call to update");
			goto unlock;
		}
		reply = janus_2n1_videocall_new_event("set");
		if(jsep != NULL) {
			if(!janus_2n1_videocall_validate_jsep(jsep, NULL, error_cause, sizeof(error_cause))) {
				json_decref(reply);
				reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_INVALID_SDP, error_cause);
				goto unlock;
			}
			{
				json_t *event = janus_2n1_videocall_new_event("update");
				json_t *result = janus_2n1_videocall_result_object(event);
				json_object_set_new(result, "username", json_string(session->user->username));
				janus_2n1_videocall_add_notification(&notifications, session->user->active_peer->session, NULL, event, json_deep_copy(jsep), FALSE);
			}
		}
	} else if(!strcasecmp(request, "trickle")) {
		json_t *candidate = json_object_get(message, "candidate");
		json_t *candidates = json_object_get(message, "candidates");
		if(session->user == NULL) {
			reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_REGISTER_FIRST, "Register before trickling candidates");
			goto unlock;
		}
		if(session->user->active_peer == NULL || !janus_2n1_videocall_session_is_usable(session->user->active_peer->session)) {
			reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_NO_CALL, "No active call for candidate forwarding");
			goto unlock;
		}
		if(candidate == NULL && candidates == NULL) {
			reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_MISSING_ELEMENT, "Missing 'candidate' or 'candidates'");
			goto unlock;
		}
		if(candidate != NULL && !json_is_object(candidate)) {
			reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_INVALID_ELEMENT, "'candidate' must be an object");
			goto unlock;
		}
		if(candidates != NULL && !json_is_array(candidates)) {
			reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_INVALID_ELEMENT, "'candidates' must be an array");
			goto unlock;
		}
		reply = janus_2n1_videocall_new_event("trickle");
		{
			json_t *event = janus_2n1_videocall_new_event("trickle");
			json_t *result = janus_2n1_videocall_result_object(event);
			json_object_set_new(result, "username", json_string(session->user->username));
			if(candidate != NULL)
				json_object_set_new(result, "candidate", json_deep_copy(candidate));
			if(candidates != NULL)
				json_object_set_new(result, "candidates", json_deep_copy(candidates));
			janus_2n1_videocall_add_notification(&notifications, session->user->active_peer->session, NULL, event, NULL, FALSE);
		}
	} else if(!strcasecmp(request, "hangup")) {
		const char *reason = json_string_value(json_object_get(message, "reason"));
		const char *peer_username = json_string_value(json_object_get(message, "username"));
		GList *snapshot = NULL, *item = NULL;
		const char *hangup_reason = reason ? reason : "Explicit hangup";
		if(session->user == NULL) {
			reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_REGISTER_FIRST, "Register before hanging up");
			goto unlock;
		}
		reply = janus_2n1_videocall_new_event("hangup");
		json_object_set_new(janus_2n1_videocall_result_object(reply), "username", json_string(session->user->username));
		json_object_set_new(janus_2n1_videocall_result_object(reply), "reason", json_string(hangup_reason));
		if(session->user->active_peer != NULL) {
			janus_2n1_videocall_user *peer = session->user->active_peer;
			session->user->active_peer = NULL;
			if(peer->active_peer == session->user)
				peer->active_peer = NULL;
			janus_2n1_videocall_refresh_user_state_locked(session->user);
			janus_2n1_videocall_refresh_user_state_locked(peer);
			janus_2n1_videocall_notify_hangup_locked(peer, session->user->username, hangup_reason, &notifications, TRUE);
		} else if(session->user->outgoing_invites != NULL) {
			snapshot = g_list_copy(session->user->outgoing_invites);
			for(item = snapshot; item != NULL; item = item->next) {
				janus_2n1_videocall_invite *invite = item->data;
				if(invite == NULL)
					continue;
				janus_2n1_videocall_notify_hangup_locked(invite->callee, session->user->username, hangup_reason, &notifications, FALSE);
				janus_2n1_videocall_remove_invite_locked(invite);
			}
			g_list_free(snapshot);
			janus_2n1_videocall_refresh_user_state_locked(session->user);
		} else if(session->user->incoming_invites != NULL) {
			if(peer_username != NULL) {
				janus_2n1_videocall_invite *invite = NULL;
				normalized_peer_username = janus_2n1_videocall_normalize_username(peer_username);
				if(normalized_peer_username == NULL) {
					json_decref(reply);
					reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_MISSING_ELEMENT, "Missing or invalid 'username'");
					goto unlock;
				}
				invite = janus_2n1_videocall_find_incoming_invite_locked(session->user, normalized_peer_username);
				if(invite == NULL) {
					json_decref(reply);
					reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_NO_CALL, "No pending caller matches the provided username");
					goto unlock;
				}
				janus_2n1_videocall_notify_hangup_locked(invite->caller, session->user->username, hangup_reason, &notifications, FALSE);
				janus_2n1_videocall_remove_invite_locked(invite);
			} else {
				snapshot = g_list_copy(session->user->incoming_invites);
				for(item = snapshot; item != NULL; item = item->next) {
					janus_2n1_videocall_invite *invite = item->data;
					if(invite == NULL)
						continue;
					janus_2n1_videocall_notify_hangup_locked(invite->caller, session->user->username, hangup_reason, &notifications, FALSE);
					janus_2n1_videocall_remove_invite_locked(invite);
				}
				g_list_free(snapshot);
			}
			janus_2n1_videocall_refresh_user_state_locked(session->user);
		}
	} else {
		reply = janus_2n1_videocall_new_error(JANUS_2N1_VIDEOCALL_ERROR_INVALID_REQUEST, "Unknown request");
	}

unlock:
	g_mutex_unlock(&users_mutex);

done:
	if(reply != NULL) {
		janus_2n1_videocall_push_event(handle, transaction, reply, NULL);
		json_decref(reply);
	}
	g_free(normalized_username);
	g_free(normalized_peer_username);
	janus_2n1_videocall_process_notifications(notifications);
	return janus_plugin_result_new(JANUS_PLUGIN_OK_WAIT, NULL, NULL);
}
