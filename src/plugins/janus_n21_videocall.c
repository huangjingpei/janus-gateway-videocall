/*!
 * \file   janus_n21_videocall.c
 * \author OpenAI
 * \copyright GNU General Public License v3
 * \brief  Janus N-to-1 queued signaling-only video call plugin
 * \details
 * Multiple callers (主叫) can call the same callee (被叫) at the same time.
 * They enter a server-side queue.  The callee can see the queue and choose
 * to accept any one of the waiting callers.  When a caller is accepted all
 * other waiting callers are NOT cancelled — they stay in the queue unless
 * the callee explicitly rejects them or they time out.
 *
 * Key behaviours
 * --------------
 * - **Queuing**: callers that cannot be answered immediately are queued,
 *   not rejected.
 * - **Timeout**: each queued caller has a per-call wait timeout (default
 *   30 s, configurable via JANUS_N21_VIDEOCALL_WAIT_TIMEOUT_SEC).  When it
 *   expires, the caller receives a "hangup" event with reason "Wait timeout"
 *   and is removed from the queue.  The callee receives an updated queue
 *   notification.
 * - **In-call timeout**: while in an active call the server does not
 *   enforce any timeout; the clients are expected to handle that.
 * - **Signaling-only**: no RTP/RTCP is relayed.
 *
 * Supported requests
 * ------------------
 *   register    { "request":"register",  "username":"<name>" }
 *   unregister  { "request":"unregister" }
 *   list        { "request":"list" }
 *   call        { "request":"call", "username":"<callee>" }  + JSEP offer
 *   accept      { "request":"accept", "username":"<caller>" } + JSEP answer
 *   set         { "request":"set" }                           + optional JSEP
 *   trickle     { "request":"trickle", "candidate":{...}|"candidates":[...] }
 *   reject      { "request":"reject", "username":"<caller>" (optional) }
 *                 Callee rejects a queued caller.  Without username, ALL
 *                 waiting callers are rejected.  Rejected callers receive
 *                 a "rejected" event (distinct from a normal "hangup").
 *   hangup      { "request":"hangup", "username":"<username>" (optional),
 *                 "reason":"<text>" }
 *
 * Events pushed to client
 * -----------------------
 *   registered   { "result":{"event":"registered","username":"..."} }
 *   unregistered { "result":{"event":"unregistered"} }
 *   calling      { "result":{"event":"calling","username":"<callee>","position":N} }
 *   incomingcall { "result":{"event":"incomingcall","username":"<caller>",
 *                            "position":N,"queue_length":N} } + JSEP offer
 *   queued       { "result":{"event":"queued","username":"<callee>",
 *                            "position":N,"queue_length":N} }
 *   queue        { "result":{"event":"queue","queue_length":N,
 *                            "callers":[{"username":"...","position":N},...]} }
 *   accepted     { "result":{"event":"accepted","username":"<peer>"} }
 *                  + JSEP answer (to the caller)
 *   rejected     { "result":{"event":"rejected","username":"<peer>",
 *                            "reason":"..."} }
 *                  Sent to a caller when the callee explicitly rejects them
 *                  (via "reject" request) or when a queued caller times out.
 *   hangup       { "result":{"event":"hangup","username":"<peer>",
 *                            "reason":"..."} }
 *   trickle      { "result":{"event":"trickle","username":"<peer>",
 *                            "candidate":{...}|"candidates":[...]} }
 *   update       { "result":{"event":"update","username":"<peer>"} } + JSEP
 *   set          { "result":{"event":"set"} }
 *   list         { "result":{"event":"list","list":[...]} }
 */

#include "plugin.h"

#include <jansson.h>
#include <string.h>

#include "../debug.h"

/* -------------------------------------------------------------------------- */
/* Plugin information                                                          */
/* -------------------------------------------------------------------------- */

#define JANUS_N21_VIDEOCALL_VERSION         3
#define JANUS_N21_VIDEOCALL_VERSION_STRING  "0.0.3"
#define JANUS_N21_VIDEOCALL_DESCRIPTION     "Queued signaling-only N-to-1 video call plugin for Janus."
#define JANUS_N21_VIDEOCALL_NAME            "JANUS N-to-1 VideoCall plugin"
#define JANUS_N21_VIDEOCALL_AUTHOR          "OpenAI"
#define JANUS_N21_VIDEOCALL_PACKAGE         "janus.plugin.n21_videocall"

/* Default wait-queue timeout in seconds (caller waiting to be answered) */
#define JANUS_N21_VIDEOCALL_WAIT_TIMEOUT_SEC  30

/* Error codes */
#define JANUS_N21_VIDEOCALL_ERROR_UNKNOWN_ERROR       499
#define JANUS_N21_VIDEOCALL_ERROR_NO_MESSAGE          470
#define JANUS_N21_VIDEOCALL_ERROR_INVALID_JSON        471
#define JANUS_N21_VIDEOCALL_ERROR_INVALID_REQUEST     472
#define JANUS_N21_VIDEOCALL_ERROR_REGISTER_FIRST      473
#define JANUS_N21_VIDEOCALL_ERROR_INVALID_ELEMENT     474
#define JANUS_N21_VIDEOCALL_ERROR_MISSING_ELEMENT     475
#define JANUS_N21_VIDEOCALL_ERROR_USERNAME_TAKEN      476
#define JANUS_N21_VIDEOCALL_ERROR_ALREADY_REGISTERED  477
#define JANUS_N21_VIDEOCALL_ERROR_NO_SUCH_USERNAME    478
#define JANUS_N21_VIDEOCALL_ERROR_ALREADY_IN_CALL     480
#define JANUS_N21_VIDEOCALL_ERROR_NO_CALL             481
#define JANUS_N21_VIDEOCALL_ERROR_MISSING_SDP         482
#define JANUS_N21_VIDEOCALL_ERROR_INVALID_SDP         483

/* -------------------------------------------------------------------------- */
/* Forward declarations                                                        */
/* -------------------------------------------------------------------------- */

janus_plugin *create(void);
int   janus_n21_videocall_init(janus_callbacks *callback, const char *config_path);
void  janus_n21_videocall_destroy(void);
int   janus_n21_videocall_get_api_compatibility(void);
int   janus_n21_videocall_get_version(void);
const char *janus_n21_videocall_get_version_string(void);
const char *janus_n21_videocall_get_description(void);
const char *janus_n21_videocall_get_name(void);
const char *janus_n21_videocall_get_author(void);
const char *janus_n21_videocall_get_package(void);
void  janus_n21_videocall_create_session(janus_plugin_session *handle, int *error);
struct janus_plugin_result *janus_n21_videocall_handle_message(
	janus_plugin_session *handle, char *transaction, json_t *message, json_t *jsep);
void  janus_n21_videocall_setup_media(janus_plugin_session *handle);
void  janus_n21_videocall_hangup_media(janus_plugin_session *handle);
void  janus_n21_videocall_destroy_session(janus_plugin_session *handle, int *error);
json_t *janus_n21_videocall_query_session(janus_plugin_session *handle);

/* -------------------------------------------------------------------------- */
/* Plugin descriptor                                                           */
/* -------------------------------------------------------------------------- */

static janus_plugin janus_n21_videocall_plugin =
	JANUS_PLUGIN_INIT(
		.init                  = janus_n21_videocall_init,
		.destroy               = janus_n21_videocall_destroy,
		.get_api_compatibility = janus_n21_videocall_get_api_compatibility,
		.get_version           = janus_n21_videocall_get_version,
		.get_version_string    = janus_n21_videocall_get_version_string,
		.get_description       = janus_n21_videocall_get_description,
		.get_name              = janus_n21_videocall_get_name,
		.get_author            = janus_n21_videocall_get_author,
		.get_package           = janus_n21_videocall_get_package,
		.create_session        = janus_n21_videocall_create_session,
		.handle_message        = janus_n21_videocall_handle_message,
		.setup_media           = janus_n21_videocall_setup_media,
		.hangup_media          = janus_n21_videocall_hangup_media,
		.destroy_session       = janus_n21_videocall_destroy_session,
		.query_session         = janus_n21_videocall_query_session,
	);

/* -------------------------------------------------------------------------- */
/* Data structures                                                             */
/* -------------------------------------------------------------------------- */

typedef enum janus_n21_videocall_status {
	JANUS_N21_VIDEOCALL_STATUS_NONE = 0,  /* not registered */
	JANUS_N21_VIDEOCALL_STATUS_IDLE,      /* registered, idle */
	JANUS_N21_VIDEOCALL_STATUS_CALLING,   /* caller: in the callee's wait queue */
	JANUS_N21_VIDEOCALL_STATUS_RINGING,   /* callee: has callers in queue */
	JANUS_N21_VIDEOCALL_STATUS_INCALL,    /* in an active call */
} janus_n21_videocall_status;

typedef struct janus_n21_videocall_user janus_n21_videocall_user;

/*
 * A queue entry links one caller to one callee and carries the SDP offer
 * so it can be re-delivered on demand.
 */
typedef struct janus_n21_videocall_queue_entry {
	janus_n21_videocall_user *caller;
	janus_n21_videocall_user *callee;
	gint64  enqueue_time_us;  /* g_get_monotonic_time() when queued */
	guint   timeout_sec;      /* per-entry timeout, 0 = use default */
	GSource *timeout_source;  /* GLib timer source (NULL if not running) */
} janus_n21_videocall_queue_entry;

struct janus_n21_videocall_user {
	gchar *username;
	janus_plugin_session *session;
	janus_n21_videocall_status status;
	struct janus_n21_videocall_user *active_peer;
	/* Callee side: FIFO queue of waiting callers */
	GQueue *pending_callers;  /* GQueue<janus_n21_videocall_queue_entry*> */
	/* Caller side: back-pointer to the queue entry (if queued) */
	janus_n21_videocall_queue_entry *queue_entry;
};

typedef struct janus_n21_videocall_session {
	janus_plugin_session        *handle;
	janus_n21_videocall_user    *user;
	volatile gint                destroyed;
} janus_n21_videocall_session;

/* Deferred notification */
typedef struct janus_n21_videocall_notification {
	janus_plugin_session *handle;
	char    *transaction;
	json_t  *event;
	json_t  *jsep;
	gboolean close_pc;
} janus_n21_videocall_notification;

/* Timeout callback context */
typedef struct janus_n21_videocall_timeout_ctx {
	janus_n21_videocall_queue_entry *entry;
} janus_n21_videocall_timeout_ctx;

/* -------------------------------------------------------------------------- */
/* Global state                                                                */
/* -------------------------------------------------------------------------- */

static volatile gint initialized = 0, stopping = 0;
static janus_callbacks *gateway = NULL;
static GMutex      users_mutex;
static GHashTable *users = NULL;   /* username -> janus_n21_videocall_user */
static GMainContext *timer_ctx  = NULL;
static GMainLoop    *timer_loop = NULL;
static GThread      *timer_thread = NULL;

/* -------------------------------------------------------------------------- */
/* Utility helpers                                                             */
/* -------------------------------------------------------------------------- */

static gboolean janus_n21_videocall_session_is_usable(janus_plugin_session *handle) {
	return handle != NULL && !g_atomic_int_get(&handle->stopped) && handle->plugin_handle != NULL;
}

static const char *janus_n21_videocall_status_to_string(janus_n21_videocall_status status) {
	switch(status) {
		case JANUS_N21_VIDEOCALL_STATUS_IDLE:    return "idle";
		case JANUS_N21_VIDEOCALL_STATUS_CALLING: return "calling";
		case JANUS_N21_VIDEOCALL_STATUS_RINGING: return "ringing";
		case JANUS_N21_VIDEOCALL_STATUS_INCALL:  return "incall";
		default:                                  return "unregistered";
	}
}

static void janus_n21_videocall_refresh_user_state_locked(janus_n21_videocall_user *user) {
	if(user == NULL) return;
	if(user->active_peer != NULL) {
		user->status = JANUS_N21_VIDEOCALL_STATUS_INCALL;
	} else if(user->queue_entry != NULL) {
		user->status = JANUS_N21_VIDEOCALL_STATUS_CALLING;
	} else if(user->pending_callers != NULL && !g_queue_is_empty(user->pending_callers)) {
		user->status = JANUS_N21_VIDEOCALL_STATUS_RINGING;
	} else {
		user->status = JANUS_N21_VIDEOCALL_STATUS_IDLE;
	}
}

static char *janus_n21_videocall_normalize_username(const char *username) {
	char *normalized = NULL;
	if(username == NULL) return NULL;
	normalized = g_strdup(username);
	if(normalized == NULL) return NULL;
	g_strstrip(normalized);
	if(*normalized == '\0') { g_free(normalized); return NULL; }
	return normalized;
}

/* -------------------------------------------------------------------------- */
/* Notification queue helpers                                                  */
/* -------------------------------------------------------------------------- */

static void janus_n21_videocall_add_notification(GList **notifications,
		janus_plugin_session *handle, const char *transaction,
		json_t *event, json_t *jsep, gboolean close_pc) {
	janus_n21_videocall_notification *n = NULL;
	if(notifications == NULL || handle == NULL || event == NULL) return;
	n = g_malloc0(sizeof(janus_n21_videocall_notification));
	n->handle      = handle;
	n->transaction = transaction ? g_strdup(transaction) : NULL;
	n->event       = event;
	n->jsep        = jsep;
	n->close_pc    = close_pc;
	*notifications = g_list_append(*notifications, n);
}

static void janus_n21_videocall_process_notifications(GList *notifications) {
	GList *item = notifications;
	while(item != NULL) {
		janus_n21_videocall_notification *n = item->data;
		if(n != NULL) {
			if(janus_n21_videocall_session_is_usable(n->handle) && gateway != NULL)
				gateway->push_event(n->handle, &janus_n21_videocall_plugin,
					n->transaction, n->event, n->jsep);
			if(n->close_pc && gateway != NULL && n->handle != NULL)
				gateway->close_pc(n->handle);
			g_free(n->transaction);
			if(n->event) json_decref(n->event);
			if(n->jsep)  json_decref(n->jsep);
			g_free(n);
		}
		item = item->next;
	}
	g_list_free(notifications);
}

/* -------------------------------------------------------------------------- */
/* JSON helpers                                                                */
/* -------------------------------------------------------------------------- */

static json_t *janus_n21_videocall_new_event(const char *event_name) {
	json_t *event = json_object();
	json_object_set_new(event, "n21_videocall", json_string("event"));
	if(event_name != NULL) {
		json_t *result = json_object();
		json_object_set_new(result, "event", json_string(event_name));
		json_object_set_new(event, "result", result);
	}
	return event;
}

static json_t *janus_n21_videocall_new_error(int error_code, const char *error) {
	json_t *event = janus_n21_videocall_new_event(NULL);
	json_object_set_new(event, "error_code", json_integer(error_code));
	json_object_set_new(event, "error", json_string(error ? error : "Unknown error"));
	return event;
}

static json_t *janus_n21_videocall_result_object(json_t *event) {
	return event ? json_object_get(event, "result") : NULL;
}

static gboolean janus_n21_videocall_validate_jsep(json_t *jsep, const char *expected_type,
		char *error, size_t error_len) {
	const char *type = NULL, *sdp = NULL;
	if(jsep == NULL)             { g_snprintf(error, error_len, "Missing JSEP"); return FALSE; }
	if(!json_is_object(jsep))    { g_snprintf(error, error_len, "JSEP must be a JSON object"); return FALSE; }
	type = json_string_value(json_object_get(jsep, "type"));
	sdp  = json_string_value(json_object_get(jsep, "sdp"));
	if(type == NULL || sdp == NULL || *sdp == '\0') {
		g_snprintf(error, error_len, "JSEP must contain string fields 'type' and 'sdp'");
		return FALSE;
	}
	if(expected_type != NULL && strcasecmp(type, expected_type) != 0) {
		g_snprintf(error, error_len, "Expected a JSEP %s, got %s", expected_type, type);
		return FALSE;
	}
	if(expected_type == NULL && strcasecmp(type, "offer") != 0 && strcasecmp(type, "answer") != 0) {
		g_snprintf(error, error_len, "JSEP type must be 'offer' or 'answer'");
		return FALSE;
	}
	return TRUE;
}

/* -------------------------------------------------------------------------- */
/* Queue helpers (must be called with users_mutex held)                       */
/* -------------------------------------------------------------------------- */

static gint janus_n21_videocall_queue_position_locked(
		janus_n21_videocall_user *callee, janus_n21_videocall_user *caller) {
	GList *item = NULL;
	gint pos = 1;
	if(callee == NULL || caller == NULL || callee->pending_callers == NULL) return 0;
	for(item = callee->pending_callers->head; item != NULL; item = item->next) {
		janus_n21_videocall_queue_entry *e = item->data;
		if(e != NULL && e->caller == caller) return pos;
		pos++;
	}
	return 0;
}

static janus_n21_videocall_queue_entry *janus_n21_videocall_find_queue_entry_locked(
		janus_n21_videocall_user *callee, const char *caller_username) {
	GList *item = NULL;
	if(callee == NULL || caller_username == NULL || callee->pending_callers == NULL) return NULL;
	for(item = callee->pending_callers->head; item != NULL; item = item->next) {
		janus_n21_videocall_queue_entry *e = item->data;
		if(e != NULL && e->caller != NULL &&
				!g_strcmp0(e->caller->username, caller_username))
			return e;
	}
	return NULL;
}

/* Build the JSON queue array for a callee */
static json_t *janus_n21_videocall_build_queue_array_locked(janus_n21_videocall_user *callee) {
	GList *item = NULL;
	gint pos = 1;
	json_t *arr = json_array();
	if(callee == NULL || callee->pending_callers == NULL) return arr;
	for(item = callee->pending_callers->head; item != NULL; item = item->next) {
		janus_n21_videocall_queue_entry *e = item->data;
		json_t *entry = NULL;
		if(e == NULL || e->caller == NULL || e->caller->username == NULL) continue;
		entry = json_object();
		json_object_set_new(entry, "username", json_string(e->caller->username));
		json_object_set_new(entry, "position", json_integer(pos++));
		json_array_append_new(arr, entry);
	}
	return arr;
}

/*
 * Push "queue" update events to the callee and "queued" position events
 * to all waiting callers.
 */
static void janus_n21_videocall_broadcast_queue_update_locked(
		janus_n21_videocall_user *callee, GList **notifications) {
	GList *item = NULL;
	gint queue_len = 0;
	gint pos = 1;

	if(callee == NULL || notifications == NULL) return;
	queue_len = callee->pending_callers ? (gint)g_queue_get_length(callee->pending_callers) : 0;

	/* Notify the callee */
	if(janus_n21_videocall_session_is_usable(callee->session)) {
		json_t *event  = janus_n21_videocall_new_event("queue");
		json_t *result = janus_n21_videocall_result_object(event);
		json_object_set_new(result, "queue_length", json_integer(queue_len));
		json_object_set_new(result, "callers",
			janus_n21_videocall_build_queue_array_locked(callee));
		janus_n21_videocall_add_notification(notifications, callee->session, NULL, event, NULL, FALSE);
	}

	if(callee->pending_callers == NULL) return;
	for(item = callee->pending_callers->head; item != NULL; item = item->next) {
		janus_n21_videocall_queue_entry *e = item->data;
		json_t *event = NULL, *result = NULL;
		if(e == NULL || !janus_n21_videocall_session_is_usable(e->caller->session)) {
			pos++; continue;
		}
		event  = janus_n21_videocall_new_event("queued");
		result = janus_n21_videocall_result_object(event);
		json_object_set_new(result, "username",     json_string(callee->username));
		json_object_set_new(result, "position",     json_integer(pos++));
		json_object_set_new(result, "queue_length", json_integer(queue_len));
		janus_n21_videocall_add_notification(notifications, e->caller->session, NULL, event, NULL, FALSE);
	}
}

/* -------------------------------------------------------------------------- */
/* Wait-timeout machinery                                                      */
/* -------------------------------------------------------------------------- */

/*
 * Timer thread: runs a GMainLoop so GLib timeout sources can fire from a
 * background thread without blocking the caller.
 */
static gpointer janus_n21_videocall_timer_thread_func(gpointer data) {
	(void)data;
	g_main_loop_run(timer_loop);
	return NULL;
}

/*
 * Called from the GLib timer thread when a caller's wait timeout fires.
 * We grab the global mutex, remove the entry from the queue, notify both
 * sides, then release.
 */
static gboolean janus_n21_videocall_wait_timeout_cb(gpointer user_data) {
	janus_n21_videocall_timeout_ctx *ctx = user_data;
	janus_n21_videocall_queue_entry *entry = NULL;
	janus_n21_videocall_user *caller = NULL;
	janus_n21_videocall_user *callee = NULL;
	GList *notifications = NULL;

	if(ctx == NULL) return G_SOURCE_REMOVE;
	entry = ctx->entry;
	g_free(ctx);

	if(!g_atomic_int_get(&initialized) || g_atomic_int_get(&stopping)) {
		if(entry) g_free(entry);
		return G_SOURCE_REMOVE;
	}

	g_mutex_lock(&users_mutex);
	if(entry == NULL) goto unlock_timeout;
	caller = entry->caller;
	callee = entry->callee;
	if(caller == NULL || callee == NULL) goto unlock_timeout;

	/* Check the entry is still in the queue */
	if(caller->queue_entry != entry) goto unlock_timeout;

	/* Remove from queue */
	g_queue_remove(callee->pending_callers, entry);
	caller->queue_entry  = NULL;
	entry->timeout_source = NULL;  /* already firing */
	g_free(entry);
	entry = NULL;

	janus_n21_videocall_refresh_user_state_locked(caller);
	janus_n21_videocall_refresh_user_state_locked(callee);

	/* Notify caller: "rejected" because the call was not established */
	if(janus_n21_videocall_session_is_usable(caller->session)) {
		json_t *ev  = janus_n21_videocall_new_event("rejected");
		json_t *res = janus_n21_videocall_result_object(ev);
		if(callee->username != NULL)
			json_object_set_new(res, "username", json_string(callee->username));
		json_object_set_new(res, "reason", json_string("Wait timeout"));
		janus_n21_videocall_add_notification(&notifications, caller->session, NULL, ev, NULL, FALSE);
	}

	/* Update queue for callee and remaining callers */
	janus_n21_videocall_broadcast_queue_update_locked(callee, &notifications);

unlock_timeout:
	g_mutex_unlock(&users_mutex);
	janus_n21_videocall_process_notifications(notifications);
	if(entry) g_free(entry);
	return G_SOURCE_REMOVE;
}

/*
 * Arm the per-entry timeout timer.
 * Must be called WITHOUT the mutex (since it posts to the timer thread's
 * main loop, which is thread-safe).
 */
static void janus_n21_videocall_arm_timeout(janus_n21_videocall_queue_entry *entry) {
	janus_n21_videocall_timeout_ctx *ctx = NULL;
	GSource *source = NULL;
	guint timeout_sec = 0;
	if(entry == NULL || timer_ctx == NULL) return;
	timeout_sec = entry->timeout_sec > 0 ? entry->timeout_sec : JANUS_N21_VIDEOCALL_WAIT_TIMEOUT_SEC;
	ctx = g_malloc0(sizeof(janus_n21_videocall_timeout_ctx));
	ctx->entry = entry;
	source = g_timeout_source_new_seconds(timeout_sec);
	g_source_set_callback(source, janus_n21_videocall_wait_timeout_cb, ctx, NULL);
	g_source_attach(source, timer_ctx);
	entry->timeout_source = source;
	/* transfer ref to the main context; we keep a pointer for cancellation */
}

/*
 * Cancel and destroy a pending timeout timer.
 * Must be called while holding users_mutex.
 */
static void janus_n21_videocall_cancel_timeout_locked(janus_n21_videocall_queue_entry *entry) {
	if(entry == NULL || entry->timeout_source == NULL) return;
	g_source_destroy(entry->timeout_source);
	g_source_unref(entry->timeout_source);
	entry->timeout_source = NULL;
}

/* -------------------------------------------------------------------------- */
/* User / entry cleanup (must be called with users_mutex held)                */
/* -------------------------------------------------------------------------- */

static void janus_n21_videocall_free_queue_entry(janus_n21_videocall_queue_entry *e) {
	if(e == NULL) return;
	janus_n21_videocall_cancel_timeout_locked(e);
	g_free(e);
}

static void janus_n21_videocall_user_destroy(gpointer data) {
	janus_n21_videocall_user *user = data;
	if(user == NULL) return;
	g_free(user->username);
	if(user->pending_callers != NULL) {
		/* Free all queue entries */
		GList *item = user->pending_callers->head;
		while(item != NULL) {
			janus_n21_videocall_free_queue_entry(item->data);
			item = item->next;
		}
		g_queue_free(user->pending_callers);
	}
	g_free(user);
}

static void janus_n21_videocall_cleanup_user_locked(janus_n21_videocall_user *user,
		GList **notifications) {
	GList *snapshot = NULL, *item = NULL;
	if(user == NULL) return;

	/* 1. Active call */
	if(user->active_peer != NULL) {
		janus_n21_videocall_user *peer = user->active_peer;
		user->active_peer  = NULL;
		if(peer->active_peer == user) peer->active_peer = NULL;
		janus_n21_videocall_refresh_user_state_locked(peer);
		if(janus_n21_videocall_session_is_usable(peer->session)) {
			json_t *ev  = janus_n21_videocall_new_event("hangup");
			json_t *res = janus_n21_videocall_result_object(ev);
			if(user->username) json_object_set_new(res, "username", json_string(user->username));
			json_object_set_new(res, "reason", json_string("Peer disconnected"));
			janus_n21_videocall_add_notification(notifications, peer->session, NULL, ev, NULL, TRUE);
		}
	}

	/* 2. Caller role: remove self from callee's queue */
	if(user->queue_entry != NULL) {
		janus_n21_videocall_queue_entry *e = user->queue_entry;
		janus_n21_videocall_user *callee   = e->callee;
		janus_n21_videocall_cancel_timeout_locked(e);
		if(callee != NULL && callee->pending_callers != NULL)
			g_queue_remove(callee->pending_callers, e);
		user->queue_entry = NULL;
		g_free(e);
		if(callee != NULL) {
			janus_n21_videocall_refresh_user_state_locked(callee);
			janus_n21_videocall_broadcast_queue_update_locked(callee, notifications);
		}
	}

	/* 3. Callee role: cancel all queued callers */
	if(user->pending_callers != NULL && !g_queue_is_empty(user->pending_callers)) {
		snapshot = g_list_copy(user->pending_callers->head);
		for(item = snapshot; item != NULL; item = item->next) {
			janus_n21_videocall_queue_entry *e = item->data;
			if(e == NULL) continue;
			if(e->caller != NULL) {
				e->caller->queue_entry = NULL;
				janus_n21_videocall_refresh_user_state_locked(e->caller);
				if(janus_n21_videocall_session_is_usable(e->caller->session)) {
					json_t *ev  = janus_n21_videocall_new_event("hangup");
					json_t *res = janus_n21_videocall_result_object(ev);
					if(user->username)
						json_object_set_new(res, "username", json_string(user->username));
					json_object_set_new(res, "reason", json_string("Callee disconnected"));
					janus_n21_videocall_add_notification(notifications,
						e->caller->session, NULL, ev, NULL, FALSE);
				}
			}
			janus_n21_videocall_free_queue_entry(e);
		}
		g_list_free(snapshot);
		g_queue_clear(user->pending_callers);
	}

	janus_n21_videocall_refresh_user_state_locked(user);
}

/* -------------------------------------------------------------------------- */
/* Plugin lifecycle                                                            */
/* -------------------------------------------------------------------------- */

janus_plugin *create(void) {
	JANUS_LOG(LOG_VERB, "%s created!\n", JANUS_N21_VIDEOCALL_NAME);
	return &janus_n21_videocall_plugin;
}

int janus_n21_videocall_init(janus_callbacks *callback, const char *config_path) {
	(void)config_path;
	if(g_atomic_int_get(&stopping) || callback == NULL) return -1;
	gateway = callback;
	g_mutex_init(&users_mutex);
	users = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, janus_n21_videocall_user_destroy);
	/* Start the timer thread */
	timer_ctx    = g_main_context_new();
	timer_loop   = g_main_loop_new(timer_ctx, FALSE);
	timer_thread = g_thread_new("n21-timers", janus_n21_videocall_timer_thread_func, NULL);
	g_atomic_int_set(&initialized, 1);
	JANUS_LOG(LOG_INFO, "%s initialized\n", JANUS_N21_VIDEOCALL_NAME);
	return 0;
}

void janus_n21_videocall_destroy(void) {
	if(!g_atomic_int_get(&initialized)) return;
	g_atomic_int_set(&stopping, 1);
	/* Stop the timer loop */
	if(timer_loop != NULL) {
		g_main_loop_quit(timer_loop);
		if(timer_thread != NULL) {
			g_thread_join(timer_thread);
			timer_thread = NULL;
		}
		g_main_loop_unref(timer_loop);
		timer_loop = NULL;
	}
	if(timer_ctx != NULL) {
		g_main_context_unref(timer_ctx);
		timer_ctx = NULL;
	}
	g_mutex_lock(&users_mutex);
	if(users != NULL) g_hash_table_destroy(users);
	users = NULL;
	g_mutex_unlock(&users_mutex);
	g_mutex_clear(&users_mutex);
	gateway = NULL;
	g_atomic_int_set(&initialized, 0);
	g_atomic_int_set(&stopping, 0);
	JANUS_LOG(LOG_INFO, "%s destroyed\n", JANUS_N21_VIDEOCALL_NAME);
}

int         janus_n21_videocall_get_api_compatibility(void)  { return JANUS_PLUGIN_API_VERSION; }
int         janus_n21_videocall_get_version(void)            { return JANUS_N21_VIDEOCALL_VERSION; }
const char *janus_n21_videocall_get_version_string(void)     { return JANUS_N21_VIDEOCALL_VERSION_STRING; }
const char *janus_n21_videocall_get_description(void)        { return JANUS_N21_VIDEOCALL_DESCRIPTION; }
const char *janus_n21_videocall_get_name(void)               { return JANUS_N21_VIDEOCALL_NAME; }
const char *janus_n21_videocall_get_author(void)             { return JANUS_N21_VIDEOCALL_AUTHOR; }
const char *janus_n21_videocall_get_package(void)            { return JANUS_N21_VIDEOCALL_PACKAGE; }

/* -------------------------------------------------------------------------- */
/* Session management                                                          */
/* -------------------------------------------------------------------------- */

void janus_n21_videocall_create_session(janus_plugin_session *handle, int *error) {
	janus_n21_videocall_session *session = NULL;
	if(error != NULL) *error = 0;
	if(handle == NULL) { if(error != NULL) *error = -1; return; }
	session = g_malloc0(sizeof(janus_n21_videocall_session));
	session->handle = handle;
	g_atomic_int_set(&session->destroyed, 0);
	handle->plugin_handle = session;
}

void janus_n21_videocall_destroy_session(janus_plugin_session *handle, int *error) {
	janus_n21_videocall_session *session = NULL;
	GList *notifications = NULL;
	GList *arm_list = NULL;  /* entries that need timeout armed AFTER unlock */
	(void)arm_list;
	if(error != NULL) *error = 0;
	if(handle == NULL) { if(error != NULL) *error = -1; return; }
	session = (janus_n21_videocall_session *)handle->plugin_handle;
	if(session == NULL) { if(error != NULL) *error = -2; return; }
	if(!g_atomic_int_compare_and_exchange(&session->destroyed, 0, 1)) return;

	g_mutex_lock(&users_mutex);
	if(session->user != NULL) {
		janus_n21_videocall_cleanup_user_locked(session->user, &notifications);
		g_hash_table_remove(users, session->user->username);
		session->user = NULL;
	}
	g_mutex_unlock(&users_mutex);

	handle->plugin_handle = NULL;
	g_free(session);
	janus_n21_videocall_process_notifications(notifications);
}

json_t *janus_n21_videocall_query_session(janus_plugin_session *handle) {
	janus_n21_videocall_session *session = NULL;
	json_t *info = NULL;
	if(g_atomic_int_get(&stopping) || !g_atomic_int_get(&initialized) || handle == NULL)
		return NULL;
	session = (janus_n21_videocall_session *)handle->plugin_handle;
	if(session == NULL) return NULL;
	info = json_object();
	g_mutex_lock(&users_mutex);
	if(session->user == NULL) {
		json_object_set_new(info, "registered", json_false());
		json_object_set_new(info, "state",      json_string("unregistered"));
	} else {
		janus_n21_videocall_user *u = session->user;
		json_object_set_new(info, "registered", json_true());
		json_object_set_new(info, "username",   json_string(u->username));
		json_object_set_new(info, "state",
			json_string(janus_n21_videocall_status_to_string(u->status)));
		if(u->active_peer != NULL)
			json_object_set_new(info, "peer", json_string(u->active_peer->username));
		if(u->queue_entry != NULL && u->queue_entry->callee != NULL)
			json_object_set_new(info, "waiting_for",
				json_string(u->queue_entry->callee->username));
		json_object_set_new(info, "queue",
			janus_n21_videocall_build_queue_array_locked(u));
	}
	g_mutex_unlock(&users_mutex);
	return info;
}

/* -------------------------------------------------------------------------- */
/* Media callbacks (signaling-only)                                           */
/* -------------------------------------------------------------------------- */

void janus_n21_videocall_setup_media(janus_plugin_session *handle) {
	JANUS_LOG(LOG_VERB, "[%s-%p] setup_media ignored (signaling-only)\n",
		JANUS_N21_VIDEOCALL_PACKAGE, handle);
}

void janus_n21_videocall_hangup_media(janus_plugin_session *handle) {
	janus_n21_videocall_session *session = NULL;
	GList *notifications = NULL;
	if(g_atomic_int_get(&stopping) || !g_atomic_int_get(&initialized) || handle == NULL) return;
	session = (janus_n21_videocall_session *)handle->plugin_handle;
	if(session == NULL || session->user == NULL) return;

	g_mutex_lock(&users_mutex);
	if(session->user->active_peer != NULL) {
		janus_n21_videocall_user *peer = session->user->active_peer;
		session->user->active_peer = NULL;
		if(peer->active_peer == session->user) peer->active_peer = NULL;
		janus_n21_videocall_refresh_user_state_locked(session->user);
		janus_n21_videocall_refresh_user_state_locked(peer);
		if(janus_n21_videocall_session_is_usable(peer->session)) {
			json_t *ev  = janus_n21_videocall_new_event("hangup");
			json_t *res = janus_n21_videocall_result_object(ev);
			if(session->user->username)
				json_object_set_new(res, "username", json_string(session->user->username));
			json_object_set_new(res, "reason", json_string("Remote WebRTC hangup"));
			janus_n21_videocall_add_notification(&notifications, peer->session, NULL, ev, NULL, TRUE);
		}
		/* If callee has queued callers, broadcast updated queue */
		if(session->user->pending_callers != NULL &&
				!g_queue_is_empty(session->user->pending_callers))
			janus_n21_videocall_broadcast_queue_update_locked(session->user, &notifications);
	}
	g_mutex_unlock(&users_mutex);
	janus_n21_videocall_process_notifications(notifications);
}

/* -------------------------------------------------------------------------- */
/* Message handler                                                             */
/* -------------------------------------------------------------------------- */

struct janus_plugin_result *janus_n21_videocall_handle_message(
		janus_plugin_session *handle, char *transaction, json_t *message, json_t *jsep) {

	janus_n21_videocall_session *session = NULL;
	const char *request = NULL;
	json_t *reply = NULL;
	GList *notifications = NULL;
	char *normalized_username = NULL;
	char *normalized_peer_username = NULL;
	char error_cause[512];
	/* Entries to arm timeout for AFTER releasing the mutex */
	janus_n21_videocall_queue_entry *arm_entry = NULL;

	if(g_atomic_int_get(&stopping) || !g_atomic_int_get(&initialized))
		return janus_plugin_result_new(JANUS_PLUGIN_ERROR,
			g_atomic_int_get(&stopping) ? "Shutting down" : "Plugin not initialized", NULL);
	session = (janus_n21_videocall_session *)handle->plugin_handle;
	if(handle == NULL || session == NULL || g_atomic_int_get(&session->destroyed))
		return janus_plugin_result_new(JANUS_PLUGIN_ERROR,
			"No session associated with this handle", NULL);

	if(message == NULL)
		reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_NO_MESSAGE, "No message");
	else if(!json_is_object(message))
		reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_INVALID_JSON,
			"JSON body must be an object");
	if(reply != NULL) goto done;

	request = json_string_value(json_object_get(message, "request"));
	if(request == NULL) {
		reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_MISSING_ELEMENT,
			"Missing mandatory element 'request'");
		goto done;
	}

	g_mutex_lock(&users_mutex);

	/* ------------------------------------------------------------------ */
	if(!strcasecmp(request, "list")) {
		GHashTableIter iter;
		gpointer key = NULL, value = NULL;
		json_t *list = json_array();
		reply = janus_n21_videocall_new_event("list");
		g_hash_table_iter_init(&iter, users);
		while(g_hash_table_iter_next(&iter, &key, &value)) {
			janus_n21_videocall_user *u = value;
			json_t *entry = NULL;
			if(u == NULL || u->username == NULL) continue;
			entry = json_object();
			json_object_set_new(entry, "username", json_string(u->username));
			json_object_set_new(entry, "status",
				json_string(janus_n21_videocall_status_to_string(u->status)));
			json_object_set_new(entry, "queue_length",
				json_integer(u->pending_callers ? (gint)g_queue_get_length(u->pending_callers) : 0));
			json_array_append_new(list, entry);
		}
		json_object_set_new(janus_n21_videocall_result_object(reply), "list", list);

	/* ------------------------------------------------------------------ */
	} else if(!strcasecmp(request, "register")) {
		const char *username = json_string_value(json_object_get(message, "username"));
		if(session->user != NULL) {
			reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_ALREADY_REGISTERED,
				"This session is already registered");
			goto unlock;
		}
		normalized_username = janus_n21_videocall_normalize_username(username);
		if(normalized_username == NULL) {
			reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_MISSING_ELEMENT,
				"Missing or invalid 'username'");
			goto unlock;
		}
		if(g_hash_table_lookup(users, normalized_username) != NULL) {
			reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_USERNAME_TAKEN,
				"Username already taken");
			goto unlock;
		}
		session->user = g_malloc0(sizeof(janus_n21_videocall_user));
		session->user->username        = g_strdup(normalized_username);
		session->user->session         = handle;
		session->user->pending_callers = g_queue_new();
		janus_n21_videocall_refresh_user_state_locked(session->user);
		g_hash_table_insert(users, session->user->username, session->user);
		reply = janus_n21_videocall_new_event("registered");
		json_object_set_new(janus_n21_videocall_result_object(reply),
			"username", json_string(session->user->username));
		JANUS_LOG(LOG_INFO, "[%s] User '%s' registered\n",
			JANUS_N21_VIDEOCALL_PACKAGE, session->user->username);

	/* ------------------------------------------------------------------ */
	} else if(!strcasecmp(request, "unregister")) {
		if(session->user == NULL) {
			reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_REGISTER_FIRST,
				"Not registered");
			goto unlock;
		}
		janus_n21_videocall_cleanup_user_locked(session->user, &notifications);
		JANUS_LOG(LOG_INFO, "[%s] User '%s' unregistering\n",
			JANUS_N21_VIDEOCALL_PACKAGE, session->user->username);
		g_hash_table_remove(users, session->user->username);
		session->user = NULL;
		reply = janus_n21_videocall_new_event("unregistered");

	/* ------------------------------------------------------------------ */
	} else if(!strcasecmp(request, "call")) {
		/*
		 * A caller enters the callee's wait queue.
		 * The SDP offer is forwarded to the callee as an "incomingcall" event.
		 * A per-entry timeout is armed after the lock is released.
		 */
		janus_n21_videocall_user *callee = NULL;
		gint position = 0;
		const char *peer_username = json_string_value(json_object_get(message, "username"));

		if(session->user == NULL) {
			reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_REGISTER_FIRST,
				"Register before calling");
			goto unlock;
		}
		if(session->user->active_peer != NULL || session->user->queue_entry != NULL) {
			reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_ALREADY_IN_CALL,
				"Already in a call or in the queue");
			goto unlock;
		}
		if(!janus_n21_videocall_validate_jsep(jsep, "offer", error_cause, sizeof(error_cause))) {
			reply = janus_n21_videocall_new_error(
				jsep == NULL ? JANUS_N21_VIDEOCALL_ERROR_MISSING_SDP : JANUS_N21_VIDEOCALL_ERROR_INVALID_SDP,
				error_cause);
			goto unlock;
		}
		normalized_peer_username = janus_n21_videocall_normalize_username(peer_username);
		if(normalized_peer_username == NULL) {
			reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_MISSING_ELEMENT,
				"Missing or invalid 'username'");
			goto unlock;
		}
		if(!g_strcmp0(normalized_peer_username, session->user->username)) {
			reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_INVALID_REQUEST,
				"You cannot call yourself");
			goto unlock;
		}
		callee = g_hash_table_lookup(users, normalized_peer_username);
		if(callee == NULL || !janus_n21_videocall_session_is_usable(callee->session)) {
			reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_NO_SUCH_USERNAME,
				"Peer not found or offline");
			goto unlock;
		}

		/* Create and enqueue the entry */
		{
			janus_n21_videocall_queue_entry *entry = g_malloc0(sizeof(janus_n21_videocall_queue_entry));
			entry->caller         = session->user;
			entry->callee         = callee;
			entry->enqueue_time_us = g_get_monotonic_time();
			entry->timeout_sec    = JANUS_N21_VIDEOCALL_WAIT_TIMEOUT_SEC;
			g_queue_push_tail(callee->pending_callers, entry);
			session->user->queue_entry = entry;
			arm_entry = entry;  /* arm timeout after unlock */
		}

		janus_n21_videocall_refresh_user_state_locked(session->user);
		janus_n21_videocall_refresh_user_state_locked(callee);
		position = janus_n21_videocall_queue_position_locked(callee, session->user);

		/* Notify callee */
		{
			json_t *event  = janus_n21_videocall_new_event("incomingcall");
			json_t *result = janus_n21_videocall_result_object(event);
			json_object_set_new(result, "username",     json_string(session->user->username));
			json_object_set_new(result, "position",     json_integer(position));
			json_object_set_new(result, "queue_length",
				json_integer((gint)g_queue_get_length(callee->pending_callers)));
			janus_n21_videocall_add_notification(&notifications, callee->session, NULL,
				event, json_deep_copy(jsep), FALSE);
		}

		/* Update queue positions for all waiting callers */
		janus_n21_videocall_broadcast_queue_update_locked(callee, &notifications);

		reply = janus_n21_videocall_new_event("calling");
		json_object_set_new(janus_n21_videocall_result_object(reply),
			"username", json_string(callee->username));
		json_object_set_new(janus_n21_videocall_result_object(reply),
			"position", json_integer(position));
		JANUS_LOG(LOG_INFO, "[%s] '%s' entered queue for '%s' at position %d\n",
			JANUS_N21_VIDEOCALL_PACKAGE, session->user->username, callee->username, position);

	/* ------------------------------------------------------------------ */
	} else if(!strcasecmp(request, "accept")) {
		/*
		 * The callee picks one caller from the queue.
		 */
		janus_n21_videocall_queue_entry *entry = NULL;
		janus_n21_videocall_user *caller = NULL;
		const char *caller_username = json_string_value(json_object_get(message, "username"));

		if(session->user == NULL) {
			reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_REGISTER_FIRST,
				"Register before accepting");
			goto unlock;
		}
		if(session->user->active_peer != NULL) {
			reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_ALREADY_IN_CALL,
				"Finish the current call before accepting another caller");
			goto unlock;
		}
		if(!janus_n21_videocall_validate_jsep(jsep, "answer", error_cause, sizeof(error_cause))) {
			reply = janus_n21_videocall_new_error(
				jsep == NULL ? JANUS_N21_VIDEOCALL_ERROR_MISSING_SDP : JANUS_N21_VIDEOCALL_ERROR_INVALID_SDP,
				error_cause);
			goto unlock;
		}
		normalized_peer_username = janus_n21_videocall_normalize_username(caller_username);
		if(normalized_peer_username == NULL) {
			reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_MISSING_ELEMENT,
				"Missing or invalid 'username'");
			goto unlock;
		}
		entry = janus_n21_videocall_find_queue_entry_locked(session->user, normalized_peer_username);
		if(entry == NULL || !janus_n21_videocall_session_is_usable(entry->caller->session)) {
			reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_NO_CALL,
				"No queued caller matches the provided username");
			goto unlock;
		}
		caller = entry->caller;

		/* Cancel the timeout for the accepted entry */
		janus_n21_videocall_cancel_timeout_locked(entry);

		/* Remove from queue and establish call */
		g_queue_remove(session->user->pending_callers, entry);
		caller->queue_entry        = NULL;
		caller->active_peer        = session->user;
		session->user->active_peer = caller;
		g_free(entry);

		janus_n21_videocall_refresh_user_state_locked(caller);
		janus_n21_videocall_refresh_user_state_locked(session->user);

		/* Notify accepted caller (with SDP answer) */
		{
			json_t *event  = janus_n21_videocall_new_event("accepted");
			json_t *result = janus_n21_videocall_result_object(event);
			json_object_set_new(result, "username", json_string(session->user->username));
			janus_n21_videocall_add_notification(&notifications, caller->session, NULL,
				event, json_deep_copy(jsep), FALSE);
		}

		/* Update the remaining queue */
		janus_n21_videocall_broadcast_queue_update_locked(session->user, &notifications);

		reply = janus_n21_videocall_new_event("accepted");
		json_object_set_new(janus_n21_videocall_result_object(reply),
			"username", json_string(caller->username));
		JANUS_LOG(LOG_INFO, "[%s] '%s' accepted caller '%s'\n",
			JANUS_N21_VIDEOCALL_PACKAGE, session->user->username, caller->username);

	/* ------------------------------------------------------------------ */
	} else if(!strcasecmp(request, "set")) {
		/* Re-negotiation during an active call */
		if(session->user == NULL) {
			reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_REGISTER_FIRST,
				"Register before updating a call");
			goto unlock;
		}
		if(session->user->active_peer == NULL ||
				!janus_n21_videocall_session_is_usable(session->user->active_peer->session)) {
			reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_NO_CALL,
				"No active call to update");
			goto unlock;
		}
		reply = janus_n21_videocall_new_event("set");
		if(jsep != NULL) {
			if(!janus_n21_videocall_validate_jsep(jsep, NULL, error_cause, sizeof(error_cause))) {
				json_decref(reply);
				reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_INVALID_SDP, error_cause);
				goto unlock;
			}
			json_t *event  = janus_n21_videocall_new_event("update");
			json_t *result = janus_n21_videocall_result_object(event);
			json_object_set_new(result, "username", json_string(session->user->username));
			janus_n21_videocall_add_notification(&notifications,
				session->user->active_peer->session, NULL, event, json_deep_copy(jsep), FALSE);
		}

	/* ------------------------------------------------------------------ */
	} else if(!strcasecmp(request, "trickle")) {
		/*
		 * ICE candidate forwarding.
		 * - Active call → forward to active peer.
		 * - In queue (CALLING) → forward to callee.
		 * - Callee (RINGING/INCALL) → forward to the relevant caller.
		 *   If callee is in RINGING state and no specific username is given,
		 *   we forward to all queued callers.
		 */
		json_t *candidate  = json_object_get(message, "candidate");
		json_t *candidates = json_object_get(message, "candidates");
		const char *target_username = json_string_value(json_object_get(message, "username"));
		janus_plugin_session *fwd_handle = NULL;

		if(session->user == NULL) {
			reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_REGISTER_FIRST,
				"Register before trickling candidates");
			goto unlock;
		}
		if(candidate != NULL && !json_is_object(candidate)) {
			reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_INVALID_ELEMENT,
				"'candidate' must be an object");
			goto unlock;
		}
		if(candidates != NULL && !json_is_array(candidates)) {
			reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_INVALID_ELEMENT,
				"'candidates' must be an array");
			goto unlock;
		}

		if(session->user->active_peer != NULL &&
				janus_n21_videocall_session_is_usable(session->user->active_peer->session)) {
			/* In-call: forward to active peer */
			fwd_handle = session->user->active_peer->session;
			json_t *event  = janus_n21_videocall_new_event("trickle");
			json_t *result = janus_n21_videocall_result_object(event);
			json_object_set_new(result, "username", json_string(session->user->username));
			if(candidate  != NULL) json_object_set_new(result, "candidate",  json_deep_copy(candidate));
			if(candidates != NULL) json_object_set_new(result, "candidates", json_deep_copy(candidates));
			if(candidate == NULL && candidates == NULL)
				json_object_set_new(result, "completed", json_true());
			janus_n21_videocall_add_notification(&notifications, fwd_handle, NULL, event, NULL, FALSE);
			reply = janus_n21_videocall_new_event("trickle");
		} else if(session->user->queue_entry != NULL &&
				janus_n21_videocall_session_is_usable(session->user->queue_entry->callee->session)) {
			/* Caller in queue: forward to callee */
			fwd_handle = session->user->queue_entry->callee->session;
			json_t *event  = janus_n21_videocall_new_event("trickle");
			json_t *result = janus_n21_videocall_result_object(event);
			json_object_set_new(result, "username", json_string(session->user->username));
			if(candidate  != NULL) json_object_set_new(result, "candidate",  json_deep_copy(candidate));
			if(candidates != NULL) json_object_set_new(result, "candidates", json_deep_copy(candidates));
			if(candidate == NULL && candidates == NULL)
				json_object_set_new(result, "completed", json_true());
			janus_n21_videocall_add_notification(&notifications, fwd_handle, NULL, event, NULL, FALSE);
			reply = janus_n21_videocall_new_event("trickle");
		} else if(session->user->pending_callers != NULL &&
				!g_queue_is_empty(session->user->pending_callers)) {
			/* Callee in ringing state */
			if(target_username != NULL) {
				/* Forward to a specific queued caller */
				char *norm = janus_n21_videocall_normalize_username(target_username);
				janus_n21_videocall_queue_entry *e =
					janus_n21_videocall_find_queue_entry_locked(session->user, norm);
				g_free(norm);
				if(e == NULL || !janus_n21_videocall_session_is_usable(e->caller->session)) {
					reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_NO_CALL,
						"Caller not found in queue");
					goto unlock;
				}
				json_t *event  = janus_n21_videocall_new_event("trickle");
				json_t *result = janus_n21_videocall_result_object(event);
				json_object_set_new(result, "username", json_string(session->user->username));
				if(candidate  != NULL) json_object_set_new(result, "candidate",  json_deep_copy(candidate));
				if(candidates != NULL) json_object_set_new(result, "candidates", json_deep_copy(candidates));
				if(candidate == NULL && candidates == NULL)
					json_object_set_new(result, "completed", json_true());
				janus_n21_videocall_add_notification(&notifications, e->caller->session, NULL, event, NULL, FALSE);
			} else {
				/* Broadcast to all queued callers */
				GList *item = session->user->pending_callers->head;
				while(item != NULL) {
					janus_n21_videocall_queue_entry *e = item->data;
					if(e != NULL && janus_n21_videocall_session_is_usable(e->caller->session)) {
						json_t *event  = janus_n21_videocall_new_event("trickle");
						json_t *result = janus_n21_videocall_result_object(event);
						json_object_set_new(result, "username", json_string(session->user->username));
						if(candidate  != NULL) json_object_set_new(result, "candidate",  json_deep_copy(candidate));
						if(candidates != NULL) json_object_set_new(result, "candidates", json_deep_copy(candidates));
						if(candidate == NULL && candidates == NULL)
							json_object_set_new(result, "completed", json_true());
						janus_n21_videocall_add_notification(&notifications,
							e->caller->session, NULL, event, NULL, FALSE);
					}
					item = item->next;
				}
			}
			reply = janus_n21_videocall_new_event("trickle");
		} else {
			reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_NO_CALL,
				"No call or queue entry found for candidate forwarding");
		}

	/* ------------------------------------------------------------------ */
	} else if(!strcasecmp(request, "hangup")) {
		const char *reason = json_string_value(json_object_get(message, "reason"));
		const char *peer_username = json_string_value(json_object_get(message, "username"));
		const char *hangup_reason = reason ? reason : "Explicit hangup";

		if(session->user == NULL) {
			reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_REGISTER_FIRST,
				"Register before hanging up");
			goto unlock;
		}
		reply = janus_n21_videocall_new_event("hangup");
		json_object_set_new(janus_n21_videocall_result_object(reply),
			"username", json_string(session->user->username));
		json_object_set_new(janus_n21_videocall_result_object(reply),
			"reason", json_string(hangup_reason));

		if(session->user->active_peer != NULL) {
			/* Hang up an established call */
			janus_n21_videocall_user *peer = session->user->active_peer;
			session->user->active_peer = NULL;
			if(peer->active_peer == session->user) peer->active_peer = NULL;
			janus_n21_videocall_refresh_user_state_locked(session->user);
			janus_n21_videocall_refresh_user_state_locked(peer);
			if(janus_n21_videocall_session_is_usable(peer->session)) {
				json_t *ev  = janus_n21_videocall_new_event("hangup");
				json_t *res = janus_n21_videocall_result_object(ev);
				if(session->user->username)
					json_object_set_new(res, "username", json_string(session->user->username));
				json_object_set_new(res, "reason", json_string(hangup_reason));
				janus_n21_videocall_add_notification(&notifications, peer->session, NULL, ev, NULL, TRUE);
			}
			/* Broadcast queue to callee (if they have queued callers) */
			if(session->user->pending_callers != NULL &&
					!g_queue_is_empty(session->user->pending_callers))
				janus_n21_videocall_broadcast_queue_update_locked(session->user, &notifications);
		} else if(session->user->queue_entry != NULL) {
			/* Caller leaves the queue */
			janus_n21_videocall_queue_entry *e = session->user->queue_entry;
			janus_n21_videocall_user *callee = e->callee;
			janus_n21_videocall_cancel_timeout_locked(e);
			if(callee != NULL && callee->pending_callers != NULL)
				g_queue_remove(callee->pending_callers, e);
			session->user->queue_entry = NULL;
			g_free(e);
			if(callee != NULL) {
				janus_n21_videocall_refresh_user_state_locked(callee);
				janus_n21_videocall_broadcast_queue_update_locked(callee, &notifications);
			}
			janus_n21_videocall_refresh_user_state_locked(session->user);
		} else if(session->user->pending_callers != NULL &&
				!g_queue_is_empty(session->user->pending_callers)) {
			/* Callee rejects a specific caller or all callers via hangup */
			if(peer_username != NULL) {
				normalized_peer_username = janus_n21_videocall_normalize_username(peer_username);
				janus_n21_videocall_queue_entry *e =
					janus_n21_videocall_find_queue_entry_locked(session->user, normalized_peer_username);
				if(e == NULL) {
					json_decref(reply);
					reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_NO_CALL,
						"Specified caller not found in queue");
					goto unlock;
				}
				janus_n21_videocall_cancel_timeout_locked(e);
				g_queue_remove(session->user->pending_callers, e);
				if(e->caller != NULL) {
					e->caller->queue_entry = NULL;
					janus_n21_videocall_refresh_user_state_locked(e->caller);
					if(janus_n21_videocall_session_is_usable(e->caller->session)) {
						json_t *ev  = janus_n21_videocall_new_event("rejected");
						json_t *res = janus_n21_videocall_result_object(ev);
						if(session->user->username)
							json_object_set_new(res, "username", json_string(session->user->username));
						json_object_set_new(res, "reason", json_string(hangup_reason));
						janus_n21_videocall_add_notification(&notifications,
							e->caller->session, NULL, ev, NULL, FALSE);
					}
				}
				g_free(e);
				janus_n21_videocall_refresh_user_state_locked(session->user);
				janus_n21_videocall_broadcast_queue_update_locked(session->user, &notifications);
			} else {
				/* Reject ALL queued callers */
				GList *snapshot = g_list_copy(session->user->pending_callers->head);
				GList *item = NULL;
				for(item = snapshot; item != NULL; item = item->next) {
					janus_n21_videocall_queue_entry *e = item->data;
					if(e == NULL) continue;
					janus_n21_videocall_cancel_timeout_locked(e);
					if(e->caller != NULL) {
						e->caller->queue_entry = NULL;
						janus_n21_videocall_refresh_user_state_locked(e->caller);
						if(janus_n21_videocall_session_is_usable(e->caller->session)) {
							json_t *ev  = janus_n21_videocall_new_event("rejected");
							json_t *res = janus_n21_videocall_result_object(ev);
							if(session->user->username)
								json_object_set_new(res, "username", json_string(session->user->username));
							json_object_set_new(res, "reason", json_string(hangup_reason));
							janus_n21_videocall_add_notification(&notifications,
								e->caller->session, NULL, ev, NULL, FALSE);
						}
					}
					g_free(e);
				}
				g_list_free(snapshot);
				g_queue_clear(session->user->pending_callers);
				janus_n21_videocall_refresh_user_state_locked(session->user);
			}
		}

	/* ------------------------------------------------------------------ */
	} else if(!strcasecmp(request, "reject")) {
		/*
		 * The callee rejects one or all queued callers.
		 * This is semantically different from hangup: the caller receives a
		 * "rejected" event (not "hangup"), which the client can use to
		 * distinguish between "callee declined" and "call ended normally".
		 */
		const char *reject_username = json_string_value(json_object_get(message, "username"));

		if(session->user == NULL) {
			reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_REGISTER_FIRST,
				"Register before rejecting");
			goto unlock;
		}
		if(session->user->pending_callers == NULL || g_queue_is_empty(session->user->pending_callers)) {
			reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_NO_CALL,
				"No queued callers to reject");
			goto unlock;
		}
		reply = janus_n21_videocall_new_event("hangup");
		json_object_set_new(janus_n21_videocall_result_object(reply),
			"reason", json_string("Rejected"));

		if(reject_username != NULL) {
			/* Reject a specific caller */
			normalized_peer_username = janus_n21_videocall_normalize_username(reject_username);
			janus_n21_videocall_queue_entry *e =
				janus_n21_videocall_find_queue_entry_locked(session->user, normalized_peer_username);
			if(e == NULL) {
				json_decref(reply);
				reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_NO_CALL,
					"Specified caller not found in queue");
				goto unlock;
			}
			janus_n21_videocall_cancel_timeout_locked(e);
			g_queue_remove(session->user->pending_callers, e);
			if(e->caller != NULL) {
				e->caller->queue_entry = NULL;
				janus_n21_videocall_refresh_user_state_locked(e->caller);
				if(janus_n21_videocall_session_is_usable(e->caller->session)) {
					json_t *ev  = janus_n21_videocall_new_event("rejected");
					json_t *res = janus_n21_videocall_result_object(ev);
					if(session->user->username)
						json_object_set_new(res, "username", json_string(session->user->username));
					json_object_set_new(res, "reason", json_string("Rejected by callee"));
					janus_n21_videocall_add_notification(&notifications,
						e->caller->session, NULL, ev, NULL, FALSE);
				}
			}
			g_free(e);
			janus_n21_videocall_refresh_user_state_locked(session->user);
			janus_n21_videocall_broadcast_queue_update_locked(session->user, &notifications);
			JANUS_LOG(LOG_INFO, "[%s] '%s' rejected caller '%s'\n",
				JANUS_N21_VIDEOCALL_PACKAGE, session->user->username, normalized_peer_username);
		} else {
			/* Reject ALL queued callers */
			GList *snapshot = g_list_copy(session->user->pending_callers->head);
			GList *item = NULL;
			for(item = snapshot; item != NULL; item = item->next) {
				janus_n21_videocall_queue_entry *e = item->data;
				if(e == NULL) continue;
				janus_n21_videocall_cancel_timeout_locked(e);
				if(e->caller != NULL) {
					e->caller->queue_entry = NULL;
					janus_n21_videocall_refresh_user_state_locked(e->caller);
					if(janus_n21_videocall_session_is_usable(e->caller->session)) {
						json_t *ev  = janus_n21_videocall_new_event("rejected");
						json_t *res = janus_n21_videocall_result_object(ev);
						if(session->user->username)
							json_object_set_new(res, "username", json_string(session->user->username));
						json_object_set_new(res, "reason", json_string("Rejected by callee"));
						janus_n21_videocall_add_notification(&notifications,
							e->caller->session, NULL, ev, NULL, FALSE);
					}
				}
				g_free(e);
			}
			g_list_free(snapshot);
			g_queue_clear(session->user->pending_callers);
			janus_n21_videocall_refresh_user_state_locked(session->user);
			JANUS_LOG(LOG_INFO, "[%s] '%s' rejected all callers\n",
				JANUS_N21_VIDEOCALL_PACKAGE, session->user->username);
		}

	/* ------------------------------------------------------------------ */
	} else {
		reply = janus_n21_videocall_new_error(JANUS_N21_VIDEOCALL_ERROR_INVALID_REQUEST,
			"Unknown request");
	}

unlock:
	g_mutex_unlock(&users_mutex);

	/* Arm the wait-timeout for the newly queued entry (outside the lock) */
	if(arm_entry != NULL)
		janus_n21_videocall_arm_timeout(arm_entry);

done:
	if(reply != NULL) {
		gateway->push_event(handle, &janus_n21_videocall_plugin, transaction, reply, NULL);
		json_decref(reply);
	}
	g_free(normalized_username);
	g_free(normalized_peer_username);
	janus_n21_videocall_process_notifications(notifications);
	return janus_plugin_result_new(JANUS_PLUGIN_OK_WAIT, NULL, NULL);
}
