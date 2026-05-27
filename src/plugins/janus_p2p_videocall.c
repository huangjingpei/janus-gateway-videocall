/*!
 * \file   janus_p2p_videocall.c
 * \author OpenAI
 * \copyright GNU General Public License v3
 * \brief  Janus P2P VideoCall plugin
 * \details Signaling-only peer-to-peer call plugin for Janus.
 *
 * This plugin only registers users and forwards SDP/JSEP and ICE
 * candidates between two peers.  No RTP/RTCP traffic is relayed by
 * Janus: media must flow directly between browsers/devices (true P2P).
 *
 * Supported requests
 * ------------------
 *   register    { "request":"register", "username":"<name>" }
 *   unregister  { "request":"unregister" }
 *   list        { "request":"list" }
 *   call        { "request":"call",   "username":"<callee>" }   + JSEP offer
 *   accept      { "request":"accept" }                          + JSEP answer
 *   reject      { "request":"reject", "reason":"<text>" }       (callee only, while RINGING)
 *   set         { "request":"set" }                             + optional JSEP re-offer/answer
 *   trickle     { "request":"trickle", "candidate":{...} }  OR
 *               { "request":"trickle", "candidates":[...] }
 *   hangup      { "request":"hangup", "reason":"<text>" }
 *
 * Events pushed to client
 * -----------------------
 *   registered  { "result":{"event":"registered","username":"<name>"} }
 *   unregistered{ "result":{"event":"unregistered"} }
 *   incomingcall{ "result":{"event":"incomingcall","username":"<caller>"} } + JSEP offer
 *   calling     { "result":{"event":"calling","username":"<callee>"} }
 *   ringing     { "result":{"event":"ringing","username":"<callee>"} }
 *   accepted    { "result":{"event":"accepted","username":"<peer>"} } + JSEP answer
 *   rejected    { "result":{"event":"rejected","username":"<peer>","reason":"<text>"} }
 *   hangup      { "result":{"event":"hangup","username":"<peer>","reason":"<text>"} }
 *   trickle     { "result":{"event":"trickle","username":"<peer>","candidate":{...}|"candidates":[...]} }
 *   update      { "result":{"event":"update","username":"<peer>"} } + JSEP
 *   set         { "result":{"event":"set"} }
 *   list        { "result":{"event":"list","list":[...]} }
 */

#include "plugin.h"

#include <jansson.h>
#include <string.h>

#include "../debug.h"
#include "../utils.h"


/* Plugin information */
#define JANUS_P2P_VIDEOCALL_VERSION         4
#define JANUS_P2P_VIDEOCALL_VERSION_STRING  "0.0.4"
#define JANUS_P2P_VIDEOCALL_DESCRIPTION     "Simple signaling-only P2P video call plugin for Janus."
#define JANUS_P2P_VIDEOCALL_NAME            "JANUS P2P VideoCall plugin"
#define JANUS_P2P_VIDEOCALL_AUTHOR          "OpenAI"
#define JANUS_P2P_VIDEOCALL_PACKAGE         "janus.plugin.p2p_videocall"

/* Default ringing timeout in seconds (callee does not answer/reject) */
#define JANUS_P2P_VIDEOCALL_RINGING_TIMEOUT_SEC  60

/* Error codes */
#define JANUS_P2P_VIDEOCALL_ERROR_UNKNOWN_ERROR       499
#define JANUS_P2P_VIDEOCALL_ERROR_NO_MESSAGE          470
#define JANUS_P2P_VIDEOCALL_ERROR_INVALID_JSON        471
#define JANUS_P2P_VIDEOCALL_ERROR_INVALID_REQUEST     472
#define JANUS_P2P_VIDEOCALL_ERROR_REGISTER_FIRST      473
#define JANUS_P2P_VIDEOCALL_ERROR_INVALID_ELEMENT     474
#define JANUS_P2P_VIDEOCALL_ERROR_MISSING_ELEMENT     475
#define JANUS_P2P_VIDEOCALL_ERROR_USERNAME_TAKEN      476
#define JANUS_P2P_VIDEOCALL_ERROR_ALREADY_REGISTERED  477
#define JANUS_P2P_VIDEOCALL_ERROR_NO_SUCH_USERNAME    478
#define JANUS_P2P_VIDEOCALL_ERROR_ALREADY_IN_CALL     480
#define JANUS_P2P_VIDEOCALL_ERROR_NO_CALL             481
#define JANUS_P2P_VIDEOCALL_ERROR_MISSING_SDP         482
#define JANUS_P2P_VIDEOCALL_ERROR_INVALID_SDP         483

/* Plugin methods */
janus_plugin *create(void);
int janus_p2p_videocall_init(janus_callbacks *callback, const char *config_path);
void janus_p2p_videocall_destroy(void);
int janus_p2p_videocall_get_api_compatibility(void);
int janus_p2p_videocall_get_version(void);
const char *janus_p2p_videocall_get_version_string(void);
const char *janus_p2p_videocall_get_description(void);
const char *janus_p2p_videocall_get_name(void);
const char *janus_p2p_videocall_get_author(void);
const char *janus_p2p_videocall_get_package(void);
void janus_p2p_videocall_create_session(janus_plugin_session *handle, int *error);
struct janus_plugin_result *janus_p2p_videocall_handle_message(janus_plugin_session *handle, char *transaction, json_t *message, json_t *jsep);
void janus_p2p_videocall_setup_media(janus_plugin_session *handle);
void janus_p2p_videocall_hangup_media(janus_plugin_session *handle);
void janus_p2p_videocall_destroy_session(janus_plugin_session *handle, int *error);
json_t *janus_p2p_videocall_query_session(janus_plugin_session *handle);

/* Plugin setup */
static janus_plugin janus_p2p_videocall_plugin =
	JANUS_PLUGIN_INIT(
		.init = janus_p2p_videocall_init,
		.destroy = janus_p2p_videocall_destroy,

		.get_api_compatibility = janus_p2p_videocall_get_api_compatibility,
		.get_version = janus_p2p_videocall_get_version,
		.get_version_string = janus_p2p_videocall_get_version_string,
		.get_description = janus_p2p_videocall_get_description,
		.get_name = janus_p2p_videocall_get_name,
		.get_author = janus_p2p_videocall_get_author,
		.get_package = janus_p2p_videocall_get_package,

		.create_session = janus_p2p_videocall_create_session,
		.handle_message = janus_p2p_videocall_handle_message,
		.setup_media = janus_p2p_videocall_setup_media,
		.hangup_media = janus_p2p_videocall_hangup_media,
		.destroy_session = janus_p2p_videocall_destroy_session,
		.query_session = janus_p2p_videocall_query_session,
	);

/* -------------------------------------------------------------------------- */
/* Data structures                                                             */
/* -------------------------------------------------------------------------- */

typedef enum janus_p2p_videocall_status {
	JANUS_P2P_VIDEOCALL_STATUS_NONE = 0,    /* not registered */
	JANUS_P2P_VIDEOCALL_STATUS_IDLE,        /* registered, no call */
	JANUS_P2P_VIDEOCALL_STATUS_CALLING,     /* caller: sent offer, waiting for answer */
	JANUS_P2P_VIDEOCALL_STATUS_RINGING,     /* callee: received incoming call, not yet answered */
	JANUS_P2P_VIDEOCALL_STATUS_INCALL,      /* both parties: call established */
} janus_p2p_videocall_status;

typedef struct janus_p2p_videocall_user {
	gchar *username;
	janus_plugin_session *session;
	janus_p2p_videocall_status status;
	struct janus_p2p_videocall_user *peer;
	GSource *ringing_timeout_source;   /* GLib timer for ringing timeout (callee side) */
} janus_p2p_videocall_user;

/* Context passed to the GLib ringing-timeout callback */
typedef struct janus_p2p_videocall_ring_timeout_ctx {
	char *callee_username;   /* username of the callee who timed out (heap-allocated copy) */
} janus_p2p_videocall_ring_timeout_ctx;

typedef struct janus_p2p_videocall_session {
	janus_plugin_session *handle;
	janus_p2p_videocall_user *user;
	volatile gint destroyed;
} janus_p2p_videocall_session;

/* -------------------------------------------------------------------------- */
/* Global state                                                                */
/* -------------------------------------------------------------------------- */

static volatile gint initialized = 0, stopping = 0;
static janus_callbacks *gateway = NULL;
static GMutex users_mutex;
static GHashTable *users = NULL;   /* username -> janus_p2p_videocall_user */

/* Ringing timeout timer thread (GLib main loop) */
static GMainContext *g_timer_context = NULL;
static GMainLoop    *g_timer_loop    = NULL;
static GThread      *g_timer_thread  = NULL;
static gboolean g_timer_running = FALSE;

/* Timer thread entry point */
static gpointer janus_p2p_videocall_timer_thread_func(gpointer data) {
	(void)data;
	JANUS_LOG(LOG_INFO, "[%s] Ringing timeout timer thread started\n", JANUS_P2P_VIDEOCALL_PACKAGE);
	g_main_loop_run(g_timer_loop);
	JANUS_LOG(LOG_INFO, "[%s] Ringing timeout timer thread exited\n", JANUS_P2P_VIDEOCALL_PACKAGE);
	return NULL;
}

/* -------------------------------------------------------------------------- */
/* Helper utilities                                                            */
/* -------------------------------------------------------------------------- */

static const char *janus_p2p_videocall_status_to_string(janus_p2p_videocall_status status) {
	switch(status) {
		case JANUS_P2P_VIDEOCALL_STATUS_IDLE:     return "idle";
		case JANUS_P2P_VIDEOCALL_STATUS_CALLING:  return "calling";
		case JANUS_P2P_VIDEOCALL_STATUS_RINGING:  return "ringing";
		case JANUS_P2P_VIDEOCALL_STATUS_INCALL:   return "incall";
		case JANUS_P2P_VIDEOCALL_STATUS_NONE:
		default:                                   return "unregistered";
	}
}

static void janus_p2p_videocall_user_destroy(gpointer data) {
	janus_p2p_videocall_user *user = data;
	if(user == NULL)
		return;
	/* Cancel any pending ringing timeout */
	if(user->ringing_timeout_source != NULL) {
		g_source_destroy(user->ringing_timeout_source);
		g_source_unref(user->ringing_timeout_source);
		user->ringing_timeout_source = NULL;
	}
	g_free(user->username);
	user->username = NULL;
	user->session = NULL;
	user->peer = NULL;
	g_free(user);
}

static gboolean janus_p2p_videocall_session_is_usable(janus_plugin_session *handle) {
	return handle != NULL && !g_atomic_int_get(&handle->stopped) && handle->plugin_handle != NULL;
}

static gboolean janus_p2p_videocall_user_is_available(janus_p2p_videocall_user *user) {
	return user != NULL &&
		user->status == JANUS_P2P_VIDEOCALL_STATUS_IDLE &&
		user->session != NULL &&
		janus_p2p_videocall_session_is_usable(user->session);
}

static char *janus_p2p_videocall_normalize_username(const char *username) {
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

/* -------------------------------------------------------------------------- */
/* JSON event helpers                                                          */
/* -------------------------------------------------------------------------- */

static json_t *janus_p2p_videocall_new_event(const char *event_name) {
	json_t *event = json_object();
	json_object_set_new(event, "p2p_videocall", json_string("event"));
	if(event_name != NULL) {
		json_t *result = json_object();
		json_object_set_new(result, "event", json_string(event_name));
		json_object_set_new(event, "result", result);
	}
	return event;
}

static json_t *janus_p2p_videocall_new_error(int error_code, const char *error) {
	json_t *event = janus_p2p_videocall_new_event(NULL);
	json_object_set_new(event, "error_code", json_integer(error_code));
	json_object_set_new(event, "error", json_string(error ? error : "Unknown error"));
	return event;
}

static json_t *janus_p2p_videocall_result_object(json_t *event) {
	if(event == NULL)
		return NULL;
	return json_object_get(event, "result");
}

static int janus_p2p_videocall_push_event(janus_plugin_session *handle, char *transaction, json_t *event, json_t *jsep) {
	if(!janus_p2p_videocall_session_is_usable(handle) || gateway == NULL || event == NULL)
		return -1;
	return gateway->push_event(handle, &janus_p2p_videocall_plugin, transaction, event, jsep);
}

static gboolean janus_p2p_videocall_validate_jsep(json_t *jsep, const char *expected_type, char *error, size_t error_len) {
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
	sdp  = json_string_value(json_object_get(jsep, "sdp"));
	if(type == NULL || sdp == NULL || *sdp == '\0') {
		g_snprintf(error, error_len, "JSEP must contain string fields 'type' and 'sdp'");
		return FALSE;
	}
	if(expected_type != NULL && strcasecmp(type, expected_type) != 0) {
		g_snprintf(error, error_len, "Expected a JSEP %s, got %s", expected_type, type);
		return FALSE;
	}
	if(expected_type == NULL &&
			strcasecmp(type, "offer") != 0 &&
			strcasecmp(type, "answer") != 0) {
		g_snprintf(error, error_len, "JSEP type must be 'offer' or 'answer'");
		return FALSE;
	}
	return TRUE;
}

/*
 * Clear an active / pending call for `user` while holding users_mutex.
 * Also cancels any ringing timeout on the peer.
 * Fills *peer_handle and *peer_event so the caller can notify the peer
 * after releasing the lock.
 * If `event_type` is non-NULL, use it instead of the default "hangup"
 * (e.g. "rejected" for explicit reject).
 */
static void janus_p2p_videocall_clear_call_locked_ex(janus_p2p_videocall_user *user,
		const char *reason, janus_plugin_session **peer_handle_out, json_t **peer_event_out,
		const char *event_type) {
	janus_p2p_videocall_user *peer = NULL;
	const char *ev_type = NULL;
	if(peer_handle_out != NULL) *peer_handle_out = NULL;
	if(peer_event_out  != NULL) *peer_event_out  = NULL;
	if(user == NULL)
		return;
	peer = user->peer;
	user->peer = NULL;
	if(user->status != JANUS_P2P_VIDEOCALL_STATUS_NONE)
		user->status = JANUS_P2P_VIDEOCALL_STATUS_IDLE;
	if(peer == NULL)
		return;
	/* Cancel the callee's ringing timeout if active */
	if(peer->ringing_timeout_source != NULL) {
		g_source_destroy(peer->ringing_timeout_source);
		g_source_unref(peer->ringing_timeout_source);
		peer->ringing_timeout_source = NULL;
	}
	if(peer->peer == user)
		peer->peer = NULL;
	peer->status = JANUS_P2P_VIDEOCALL_STATUS_IDLE;
	if(peer_handle_out != NULL && janus_p2p_videocall_session_is_usable(peer->session))
		*peer_handle_out = peer->session;
	if(peer_event_out != NULL) {
		ev_type = (event_type != NULL) ? event_type : "hangup";
		*peer_event_out = janus_p2p_videocall_new_event(ev_type);
		json_t *result = janus_p2p_videocall_result_object(*peer_event_out);
		if(result != NULL) {
			if(user->username != NULL)
				json_object_set_new(result, "username", json_string(user->username));
			json_object_set_new(result, "reason", json_string(reason ? reason : "Call terminated"));
		}
	}
}

/* Backward-compatible wrapper that uses "hangup" as event type */
static void janus_p2p_videocall_clear_call_locked(janus_p2p_videocall_user *user,
		const char *reason, janus_plugin_session **peer_handle_out, json_t **peer_event_out) {
	janus_p2p_videocall_clear_call_locked_ex(user, reason, peer_handle_out, peer_event_out, NULL);
}

/*
 * Arm the ringing timeout on a callee user. Must be called WITHOUT holding
 * users_mutex (the callback will acquire it).
 */
static void janus_p2p_videocall_arm_ringing_timeout(janus_p2p_videocall_user *callee) {
	janus_p2p_videocall_ring_timeout_ctx *ctx = NULL;
	GSource *source = NULL;
	if(callee == NULL || g_timer_context == NULL)
		return;
	ctx = g_malloc0(sizeof(janus_p2p_videocall_ring_timeout_ctx));
	ctx->callee_username = g_strdup(callee->username);
	source = g_timeout_source_new_seconds(JANUS_P2P_VIDEOCALL_RINGING_TIMEOUT_SEC);
	g_source_set_callback(source, janus_p2p_videocall_ringing_timeout_cb, ctx, NULL);
	g_source_attach(source, g_timer_context);
	callee->ringing_timeout_source = source;
	JANUS_LOG(LOG_VERB, "[%s] Armed %ds ringing timeout for '%s'\n",
		JANUS_P2P_VIDEOCALL_PACKAGE, JANUS_P2P_VIDEOCALL_RINGING_TIMEOUT_SEC, callee->username);
}

/*
 * Cancel and destroy the ringing timeout on a callee user.
 * Caller MUST hold users_mutex.
 */
static void janus_p2p_videocall_cancel_ringing_timeout_locked(janus_p2p_videocall_user *callee) {
	if(callee == NULL || callee->ringing_timeout_source == NULL)
		return;
	g_source_destroy(callee->ringing_timeout_source);
	g_source_unref(callee->ringing_timeout_source);
	callee->ringing_timeout_source = NULL;
}

/* Ringing timeout callback – runs in the timer thread */
static gboolean janus_p2p_videocall_ringing_timeout_cb(gpointer user_data) {
	janus_p2p_videocall_ring_timeout_ctx *ctx = user_data;
	janus_p2p_videocall_user *callee = NULL;
	janus_p2p_videocall_user *caller = NULL;
	janus_plugin_session *caller_handle = NULL;
	json_t *caller_event = NULL;

	if(ctx == NULL || ctx->callee_username == NULL) {
		g_free(ctx);
		return G_SOURCE_REMOVE;
	}

	JANUS_LOG(LOG_INFO, "[%s] Ringing timeout fired for '%s'\n",
		JANUS_P2P_VIDEOCALL_PACKAGE, ctx->callee_username);

	g_mutex_lock(&users_mutex);

	/* Look up the callee by username */
	callee = g_hash_table_lookup(users, ctx->callee_username);
	if(callee == NULL ||
			callee->status != JANUS_P2P_VIDEOCALL_STATUS_RINGING ||
			callee->peer == NULL) {
		/* Already cleared or invalid state */
		goto done_timeout;
	}

	caller = callee->peer;
	if(caller == NULL) goto done_timeout;

	/* Build a "rejected" event for the caller with reason "Ringing timeout" */
	if(janus_p2p_videocall_session_is_usable(caller->session)) {
		caller_handle = caller->session;
		caller_event = janus_p2p_videocall_new_event("rejected");
		json_object_set_new(janus_p2p_videocall_result_object(caller_event),
			"username", json_string(callee->username));
		json_object_set_new(janus_p2p_videocall_result_object(caller_event),
			"reason", json_string("Ringing timeout"));
	}

	/* Clear the call relationship */
	callee->peer = NULL;
	callee->status = JANUS_P2P_VIDEOCALL_STATUS_IDLE;
	if(caller->peer == callee)
		caller->peer = NULL;
	caller->status = JANUS_P2P_VIDEOCALL_STATUS_IDLE;

	/* The timeout source is now firing – remove reference */
	callee->ringing_timeout_source = NULL;

done_timeout:
	g_mutex_unlock(&users_mutex);

	/* Notify caller outside the lock */
	if(caller_event != NULL && caller_handle != NULL) {
		janus_p2p_videocall_push_event(caller_handle, NULL, caller_event, NULL);
		json_decref(caller_event);
	}

	/* Clean up context */
	g_free(ctx->callee_username);
	g_free(ctx);

	return G_SOURCE_REMOVE;
}

/* -------------------------------------------------------------------------- */
/* Plugin lifecycle                                                            */
/* -------------------------------------------------------------------------- */

janus_plugin *create(void) {
	JANUS_LOG(LOG_VERB, "%s created!\n", JANUS_P2P_VIDEOCALL_NAME);
	return &janus_p2p_videocall_plugin;
}

int janus_p2p_videocall_init(janus_callbacks *callback, const char *config_path) {
	(void)config_path;
	if(g_atomic_int_get(&stopping))
		return -1;
	if(callback == NULL)
		return -1;
	gateway = callback;
	g_mutex_init(&users_mutex);
	users = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, janus_p2p_videocall_user_destroy);

	/* Start the timer thread for ringing timeouts */
	g_timer_context = g_main_context_new();
	g_timer_loop = g_main_loop_new(g_timer_context, FALSE);
	g_timer_running = TRUE;
	g_timer_thread = g_thread_new("p2p_vc_timer", janus_p2p_videocall_timer_thread_func, NULL);

	g_atomic_int_set(&initialized, 1);
	JANUS_LOG(LOG_INFO, "%s initialized (ringing timeout: %ds)\n",
		JANUS_P2P_VIDEOCALL_PACKAGE, JANUS_P2P_VIDEOCALL_RINGING_TIMEOUT_SEC);
	return 0;
}

void janus_p2p_videocall_destroy(void) {
	if(!g_atomic_int_get(&initialized))
		return;
	g_atomic_int_set(&stopping, 1);

	/* Stop the timer thread */
	if(g_timer_running && g_timer_loop != NULL) {
		g_main_loop_quit(g_timer_loop);
		g_timer_running = FALSE;
	}
	if(g_timer_thread != NULL) {
		g_thread_join(g_timer_thread);
		g_thread_unref(g_timer_thread);
		g_timer_thread = NULL;
	}
	if(g_timer_loop != NULL) {
		g_main_loop_unref(g_timer_loop);
		g_timer_loop = NULL;
	}
	if(g_timer_context != NULL) {
		g_main_context_unref(g_timer_context);
		g_timer_context = NULL;
	}

	g_mutex_lock(&users_mutex);
	if(users != NULL)
		g_hash_table_destroy(users);
	users = NULL;
	g_mutex_unlock(&users_mutex);
	g_mutex_clear(&users_mutex);
	gateway = NULL;
	g_atomic_int_set(&initialized, 0);
	g_atomic_int_set(&stopping, 0);
	JANUS_LOG(LOG_INFO, "%s destroyed\n", JANUS_P2P_VIDEOCALL_PACKAGE);
}

int janus_p2p_videocall_get_api_compatibility(void) { return JANUS_PLUGIN_API_VERSION; }
int janus_p2p_videocall_get_version(void)           { return JANUS_P2P_VIDEOCALL_VERSION; }
const char *janus_p2p_videocall_get_version_string(void) { return JANUS_P2P_VIDEOCALL_VERSION_STRING; }
const char *janus_p2p_videocall_get_description(void)    { return JANUS_P2P_VIDEOCALL_DESCRIPTION; }
const char *janus_p2p_videocall_get_name(void)           { return JANUS_P2P_VIDEOCALL_NAME; }
const char *janus_p2p_videocall_get_author(void)         { return JANUS_P2P_VIDEOCALL_AUTHOR; }
const char *janus_p2p_videocall_get_package(void)        { return JANUS_P2P_VIDEOCALL_PACKAGE; }

/* Forward declaration for timer callback */
static gboolean janus_p2p_videocall_ringing_timeout_cb(gpointer user_data);

/* -------------------------------------------------------------------------- */
/* Session management                                                          */
/* -------------------------------------------------------------------------- */

void janus_p2p_videocall_create_session(janus_plugin_session *handle, int *error) {
	janus_p2p_videocall_session *session = NULL;
	if(error != NULL) *error = 0;
	if(handle == NULL) {
		if(error != NULL) *error = -1;
		return;
	}
	session = g_malloc0(sizeof(janus_p2p_videocall_session));
	session->handle = handle;
	session->user = NULL;
	g_atomic_int_set(&session->destroyed, 0);
	handle->plugin_handle = session;
	JANUS_LOG(LOG_VERB, "[%s-%p] Session created\n", JANUS_P2P_VIDEOCALL_PACKAGE, handle);
}

void janus_p2p_videocall_destroy_session(janus_plugin_session *handle, int *error) {
	janus_p2p_videocall_session *session = NULL;
	janus_plugin_session *peer_handle = NULL;
	json_t *peer_event = NULL;
	if(error != NULL) *error = 0;
	if(handle == NULL) {
		if(error != NULL) *error = -1;
		return;
	}
	session = (janus_p2p_videocall_session *)handle->plugin_handle;
	if(session == NULL) {
		if(error != NULL) *error = -2;
		return;
	}
	if(!g_atomic_int_compare_and_exchange(&session->destroyed, 0, 1))
		return;

	g_mutex_lock(&users_mutex);
	if(session->user != NULL) {
		janus_p2p_videocall_clear_call_locked(session->user, "Peer disconnected", &peer_handle, &peer_event);
		g_hash_table_remove(users, session->user->username);
		session->user = NULL;
	}
	g_mutex_unlock(&users_mutex);

	handle->plugin_handle = NULL;
	g_free(session);

	/* Notify the peer outside the lock */
	if(peer_event != NULL) {
		janus_p2p_videocall_push_event(peer_handle, NULL, peer_event, NULL);
		json_decref(peer_event);
	}
	if(peer_handle != NULL && gateway != NULL)
		gateway->close_pc(peer_handle);
}

json_t *janus_p2p_videocall_query_session(janus_plugin_session *handle) {
	janus_p2p_videocall_session *session = NULL;
	json_t *info = NULL;
	if(g_atomic_int_get(&stopping) || !g_atomic_int_get(&initialized) || handle == NULL)
		return NULL;
	session = (janus_p2p_videocall_session *)handle->plugin_handle;
	if(session == NULL)
		return NULL;
	info = json_object();
	g_mutex_lock(&users_mutex);
	if(session->user == NULL) {
		json_object_set_new(info, "registered", json_false());
		json_object_set_new(info, "state", json_string("unregistered"));
	} else {
		json_object_set_new(info, "registered", json_true());
		json_object_set_new(info, "username",   json_string(session->user->username));
		json_object_set_new(info, "state",      json_string(janus_p2p_videocall_status_to_string(session->user->status)));
		if(session->user->peer != NULL && session->user->peer->username != NULL)
			json_object_set_new(info, "peer", json_string(session->user->peer->username));
	}
	g_mutex_unlock(&users_mutex);
	return info;
}

/* -------------------------------------------------------------------------- */
/* Media callbacks (signaling-only plugin, nothing to relay)                  */
/* -------------------------------------------------------------------------- */

void janus_p2p_videocall_setup_media(janus_plugin_session *handle) {
	JANUS_LOG(LOG_VERB, "[%s-%p] setup_media ignored (signaling-only)\n",
		JANUS_P2P_VIDEOCALL_PACKAGE, handle);
}

void janus_p2p_videocall_hangup_media(janus_plugin_session *handle) {
	janus_p2p_videocall_session *session = NULL;
	janus_plugin_session *peer_handle = NULL;
	json_t *peer_event = NULL;
	if(g_atomic_int_get(&stopping) || !g_atomic_int_get(&initialized) || handle == NULL)
		return;
	session = (janus_p2p_videocall_session *)handle->plugin_handle;
	if(session == NULL || session->user == NULL)
		return;
	g_mutex_lock(&users_mutex);
	if(session->user != NULL)
		janus_p2p_videocall_clear_call_locked(session->user, "Remote WebRTC hangup", &peer_handle, &peer_event);
	g_mutex_unlock(&users_mutex);
	if(peer_event != NULL) {
		janus_p2p_videocall_push_event(peer_handle, NULL, peer_event, NULL);
		json_decref(peer_event);
	}
	if(peer_handle != NULL && gateway != NULL)
		gateway->close_pc(peer_handle);
}

/* -------------------------------------------------------------------------- */
/* Message handler                                                             */
/* -------------------------------------------------------------------------- */

struct janus_plugin_result *janus_p2p_videocall_handle_message(
		janus_plugin_session *handle, char *transaction, json_t *message, json_t *jsep) {

	janus_p2p_videocall_session *session = NULL;
	const char *request = NULL;
	json_t *reply = NULL;
	json_t *peer_event = NULL;
	json_t *peer_jsep  = NULL;
	json_t *self_event = NULL;
	janus_plugin_session *peer_handle = NULL;
	char *normalized_username = NULL;
	char *normalized_peer_username = NULL;
	char error_cause[512];
	gboolean close_self_pc = FALSE;
	gboolean close_peer_pc = FALSE;
	gboolean emit_ringing  = FALSE;
	/* Set to a callee user when we need to arm the ringing timeout after unlock */
	janus_p2p_videocall_user *arm_ringing_callee = NULL;

	if(g_atomic_int_get(&stopping) || !g_atomic_int_get(&initialized))
		return janus_plugin_result_new(JANUS_PLUGIN_ERROR,
			g_atomic_int_get(&stopping) ? "Shutting down" : "Plugin not initialized", NULL);
	if(handle == NULL)
		return janus_plugin_result_new(JANUS_PLUGIN_ERROR, "No session associated with this handle", NULL);
	session = (janus_p2p_videocall_session *)handle->plugin_handle;
	if(session == NULL || g_atomic_int_get(&session->destroyed))
		return janus_plugin_result_new(JANUS_PLUGIN_ERROR, "No session associated with this handle", NULL);

	/* Basic message validation */
	if(message == NULL)
		reply = janus_p2p_videocall_new_error(JANUS_P2P_VIDEOCALL_ERROR_NO_MESSAGE, "No message");
	else if(!json_is_object(message))
		reply = janus_p2p_videocall_new_error(JANUS_P2P_VIDEOCALL_ERROR_INVALID_JSON, "JSON body must be an object");
	if(reply != NULL)
		goto done;

	request = json_string_value(json_object_get(message, "request"));
	if(request == NULL) {
		reply = janus_p2p_videocall_new_error(JANUS_P2P_VIDEOCALL_ERROR_MISSING_ELEMENT,
			"Missing mandatory element 'request'");
		goto done;
	}

	g_mutex_lock(&users_mutex);

	/* ------------------------------------------------------------------ */
	if(!strcasecmp(request, "list")) {
		/* Return all registered users */
		GHashTableIter iter;
		gpointer key = NULL, value = NULL;
		json_t *users_array = json_array();
		reply = janus_p2p_videocall_new_event("list");
		g_hash_table_iter_init(&iter, users);
		while(g_hash_table_iter_next(&iter, &key, &value)) {
			janus_p2p_videocall_user *u = value;
			if(u == NULL || u->username == NULL)
				continue;
			json_t *item = json_object();
			json_object_set_new(item, "username", json_string(u->username));
			json_object_set_new(item, "status",   json_string(janus_p2p_videocall_status_to_string(u->status)));
			json_array_append_new(users_array, item);
		}
		json_object_set_new(janus_p2p_videocall_result_object(reply), "list", users_array);

	/* ------------------------------------------------------------------ */
	} else if(!strcasecmp(request, "register")) {
		const char *username = json_string_value(json_object_get(message, "username"));
		if(session->user != NULL) {
			reply = janus_p2p_videocall_new_error(JANUS_P2P_VIDEOCALL_ERROR_ALREADY_REGISTERED,
				"This session is already registered");
			goto unlock;
		}
		normalized_username = janus_p2p_videocall_normalize_username(username);
		if(normalized_username == NULL) {
			reply = janus_p2p_videocall_new_error(JANUS_P2P_VIDEOCALL_ERROR_MISSING_ELEMENT,
				"Missing or invalid 'username'");
			goto unlock;
		}
		if(g_hash_table_lookup(users, normalized_username) != NULL) {
			reply = janus_p2p_videocall_new_error(JANUS_P2P_VIDEOCALL_ERROR_USERNAME_TAKEN,
				"Username already taken");
			goto unlock;
		}
		session->user = g_malloc0(sizeof(janus_p2p_videocall_user));
		session->user->username = g_strdup(normalized_username);
		session->user->session  = handle;
		session->user->status   = JANUS_P2P_VIDEOCALL_STATUS_IDLE;
		session->user->peer     = NULL;
		session->user->ringing_timeout_source = NULL;
		g_hash_table_insert(users, session->user->username, session->user);
		reply = janus_p2p_videocall_new_event("registered");
		json_object_set_new(janus_p2p_videocall_result_object(reply), "username",
			json_string(session->user->username));
		JANUS_LOG(LOG_INFO, "[%s] User '%s' registered\n", JANUS_P2P_VIDEOCALL_PACKAGE,
			session->user->username);

	/* ------------------------------------------------------------------ */
	} else if(!strcasecmp(request, "unregister")) {
		if(session->user == NULL) {
			reply = janus_p2p_videocall_new_error(JANUS_P2P_VIDEOCALL_ERROR_REGISTER_FIRST,
				"Not registered");
			goto unlock;
		}
		/* Clear any ongoing call first */
		if(session->user->peer != NULL) {
			janus_p2p_videocall_clear_call_locked(session->user, "User unregistered",
				&peer_handle, &peer_event);
			close_peer_pc = TRUE;
		}
		JANUS_LOG(LOG_INFO, "[%s] User '%s' unregistering\n", JANUS_P2P_VIDEOCALL_PACKAGE,
			session->user->username);
		g_hash_table_remove(users, session->user->username);
		session->user = NULL;
		reply = janus_p2p_videocall_new_event("unregistered");

	/* ------------------------------------------------------------------ */
	} else if(!strcasecmp(request, "call")) {
		janus_p2p_videocall_user *callee = NULL;
		const char *peer_username = json_string_value(json_object_get(message, "username"));
		if(session->user == NULL) {
			reply = janus_p2p_videocall_new_error(JANUS_P2P_VIDEOCALL_ERROR_REGISTER_FIRST,
				"Register before calling");
			goto unlock;
		}
		if(session->user->status != JANUS_P2P_VIDEOCALL_STATUS_IDLE) {
			reply = janus_p2p_videocall_new_error(JANUS_P2P_VIDEOCALL_ERROR_ALREADY_IN_CALL,
				"You are already in a call or signaling state");
			goto unlock;
		}
		if(!janus_p2p_videocall_validate_jsep(jsep, "offer", error_cause, sizeof(error_cause))) {
			reply = janus_p2p_videocall_new_error(
				jsep == NULL ? JANUS_P2P_VIDEOCALL_ERROR_MISSING_SDP : JANUS_P2P_VIDEOCALL_ERROR_INVALID_SDP,
				error_cause);
			goto unlock;
		}
		normalized_peer_username = janus_p2p_videocall_normalize_username(peer_username);
		if(normalized_peer_username == NULL) {
			reply = janus_p2p_videocall_new_error(JANUS_P2P_VIDEOCALL_ERROR_MISSING_ELEMENT,
				"Missing or invalid 'username'");
			goto unlock;
		}
		if(!strcmp(session->user->username, normalized_peer_username)) {
		 reply = janus_p2p_videocall_new_error(JANUS_P2P_VIDEOCALL_ERROR_INVALID_REQUEST,
				"You cannot call yourself");
			goto unlock;
		}
		callee = g_hash_table_lookup(users, normalized_peer_username);
		if(callee == NULL) {
			reply = janus_p2p_videocall_new_error(JANUS_P2P_VIDEOCALL_ERROR_NO_SUCH_USERNAME,
				"Peer not found");
			goto unlock;
		}
		if(!janus_p2p_videocall_user_is_available(callee)) {
			reply = janus_p2p_videocall_new_error(JANUS_P2P_VIDEOCALL_ERROR_ALREADY_IN_CALL,
				"Peer is busy");
			goto unlock;
		}
		session->user->status = JANUS_P2P_VIDEOCALL_STATUS_CALLING;
		session->user->peer   = callee;
		callee->status = JANUS_P2P_VIDEOCALL_STATUS_RINGING;
		callee->peer   = session->user;
		peer_handle = callee->session;
		peer_event  = janus_p2p_videocall_new_event("incomingcall");
		json_object_set_new(janus_p2p_videocall_result_object(peer_event),
			"username", json_string(session->user->username));
		peer_jsep = json_deep_copy(jsep);
		reply = janus_p2p_videocall_new_event("calling");
		json_object_set_new(janus_p2p_videocall_result_object(reply),
			"username", json_string(callee->username));
		emit_ringing = TRUE;
		arm_ringing_callee = callee;  /* arm timeout after unlock */
		JANUS_LOG(LOG_INFO, "[%s] '%s' calling '%s'\n", JANUS_P2P_VIDEOCALL_PACKAGE,
			session->user->username, callee->username);

	/* ------------------------------------------------------------------ */
	} else if(!strcasecmp(request, "accept")) {
		janus_p2p_videocall_user *caller = NULL;
		if(session->user == NULL) {
			reply = janus_p2p_videocall_new_error(JANUS_P2P_VIDEOCALL_ERROR_REGISTER_FIRST,
				"Register before accepting");
			goto unlock;
		}
		if(session->user->status != JANUS_P2P_VIDEOCALL_STATUS_RINGING || session->user->peer == NULL) {
			reply = janus_p2p_videocall_new_error(JANUS_P2P_VIDEOCALL_ERROR_NO_CALL,
				"No incoming call to accept");
			goto unlock;
		}
		if(!janus_p2p_videocall_validate_jsep(jsep, "answer", error_cause, sizeof(error_cause))) {
			reply = janus_p2p_videocall_new_error(
				jsep == NULL ? JANUS_P2P_VIDEOCALL_ERROR_MISSING_SDP : JANUS_P2P_VIDEOCALL_ERROR_INVALID_SDP,
				error_cause);
			goto unlock;
		}
		caller = session->user->peer;
		if(caller == NULL ||
				caller->status != JANUS_P2P_VIDEOCALL_STATUS_CALLING ||
				caller->peer != session->user ||
				!janus_p2p_videocall_session_is_usable(caller->session)) {
			session->user->peer   = NULL;
			session->user->status = JANUS_P2P_VIDEOCALL_STATUS_IDLE;
			reply = janus_p2p_videocall_new_error(JANUS_P2P_VIDEOCALL_ERROR_NO_CALL,
				"Caller is no longer available");
			goto unlock;
		}
		/* Cancel ringing timeout before transitioning */
		janus_p2p_videocall_cancel_ringing_timeout_locked(session->user);
		session->user->status = JANUS_P2P_VIDEOCALL_STATUS_INCALL;
		caller->status        = JANUS_P2P_VIDEOCALL_STATUS_INCALL;
		peer_handle = caller->session;
		peer_event  = janus_p2p_videocall_new_event("accepted");
		json_object_set_new(janus_p2p_videocall_result_object(peer_event),
			"username", json_string(session->user->username));
		peer_jsep = json_deep_copy(jsep);
		reply = janus_p2p_videocall_new_event("accepted");
		json_object_set_new(janus_p2p_videocall_result_object(reply),
			"username", json_string(caller->username));
		JANUS_LOG(LOG_INFO, "[%s] '%s' accepted call from '%s'\n", JANUS_P2P_VIDEOCALL_PACKAGE,
			session->user->username, caller->username);

	/* ------------------------------------------------------------------ */
	} else if(!strcasecmp(request, "reject")) {
		/*
		 * Callee explicitly rejects the incoming call while in RINGING state.
		 * Sends a "rejected" event (not "hangup") to the caller so the client
		 * can distinguish rejection from a regular hangup.
		 */
		janus_p2p_videocall_user *caller = NULL;
		const char *reject_reason = json_string_value(json_object_get(message, "reason"));
		const char *final_reason = reject_reason ? reject_reason : "Call rejected";

		if(session->user == NULL) {
			reply = janus_p2p_videocall_new_error(JANUS_P2P_VIDEOCALL_ERROR_REGISTER_FIRST,
				"Register before rejecting");
			goto unlock;
		}
		if(session->user->status != JANUS_P2P_VIDEOCALL_STATUS_RINGING || session->user->peer == NULL) {
			reply = janus_p2p_videocall_new_error(JANUS_P2P_VIDEOCALL_ERROR_NO_CALL,
				"No incoming call to reject");
			goto unlock;
		}
		caller = session->user->peer;
		if(caller == NULL ||
				!janus_p2p_videocall_session_is_usable(caller->session)) {
			/* Caller already gone – just clean up locally */
			session->user->peer = NULL;
			session->user->status = JANUS_P2P_VIDEOCALL_STATUS_IDLE;
			janus_p2p_videocall_cancel_ringing_timeout_locked(session->user);
			reply = janus_p2p_videocall_new_event("rejected");
			json_object_set_new(janus_p2p_videocall_result_object(reply),
				"reason", json_string(final_reason));
			goto unlock;
		}
		/* Use clear_call_locked_ex to send a "rejected" event to the caller */
		janus_p2p_videocall_clear_call_locked_ex(session->user, final_reason,
			&peer_handle, &peer_event, "rejected");
		close_self_pc = TRUE;
		close_peer_pc = TRUE;
		reply = janus_p2p_videocall_new_event("rejected");
		json_object_set_new(janus_p2p_videocall_result_object(reply),
			"username", json_string(caller->username));
		json_object_set_new(janus_p2p_videocall_result_object(reply),
			"reason", json_string(final_reason));
		JANUS_LOG(LOG_INFO, "[%s] '%s' rejected call from '%s': %s\n",
			JANUS_P2P_VIDEOCALL_PACKAGE, session->user->username,
			caller ? caller->username : "(gone)", final_reason);

	/* ------------------------------------------------------------------ */
	} else if(!strcasecmp(request, "set")) {
		/* Re-negotiation during an active or signaling call */
		if(session->user == NULL) {
			reply = janus_p2p_videocall_new_error(JANUS_P2P_VIDEOCALL_ERROR_REGISTER_FIRST,
				"Register before updating a call");
			goto unlock;
		}
		if(session->user->peer == NULL || session->user->status == JANUS_P2P_VIDEOCALL_STATUS_IDLE) {
			reply = janus_p2p_videocall_new_error(JANUS_P2P_VIDEOCALL_ERROR_NO_CALL,
				"No active call to update");
			goto unlock;
		}
		reply = janus_p2p_videocall_new_event("set");
		if(jsep != NULL) {
			if(!janus_p2p_videocall_validate_jsep(jsep, NULL, error_cause, sizeof(error_cause))) {
				json_decref(reply);
				reply = janus_p2p_videocall_new_error(JANUS_P2P_VIDEOCALL_ERROR_INVALID_SDP, error_cause);
				goto unlock;
			}
			if(!janus_p2p_videocall_session_is_usable(session->user->peer->session)) {
				json_decref(reply);
				reply = janus_p2p_videocall_new_error(JANUS_P2P_VIDEOCALL_ERROR_NO_CALL,
					"Peer is no longer available");
				goto unlock;
			}
			peer_handle = session->user->peer->session;
			peer_event  = janus_p2p_videocall_new_event("update");
			json_object_set_new(janus_p2p_videocall_result_object(peer_event),
				"username", json_string(session->user->username));
			peer_jsep = json_deep_copy(jsep);
		}

	/* ------------------------------------------------------------------ */
	} else if(!strcasecmp(request, "trickle")) {
		/*
		 * ICE candidate forwarding.  Allowed in CALLING, RINGING, and INCALL
		 * states so that trickle candidates sent before the answer arrive can
		 * still be forwarded.
		 */
		json_t *candidate  = json_object_get(message, "candidate");
		json_t *candidates = json_object_get(message, "candidates");
		json_t *result     = NULL;
		if(session->user == NULL) {
			reply = janus_p2p_videocall_new_error(JANUS_P2P_VIDEOCALL_ERROR_REGISTER_FIRST,
				"Register before trickling candidates");
			goto unlock;
		}
		if(session->user->peer == NULL || session->user->status == JANUS_P2P_VIDEOCALL_STATUS_IDLE) {
			reply = janus_p2p_videocall_new_error(JANUS_P2P_VIDEOCALL_ERROR_NO_CALL,
				"No active call for candidate forwarding");
			goto unlock;
		}
		if(!janus_p2p_videocall_session_is_usable(session->user->peer->session)) {
			reply = janus_p2p_videocall_new_error(JANUS_P2P_VIDEOCALL_ERROR_NO_CALL,
				"Peer is no longer available");
			goto unlock;
		}
		if(candidate == NULL && candidates == NULL) {
			/* End-of-candidates marker: forward it too */
			reply = janus_p2p_videocall_new_event("trickle");
			peer_handle = session->user->peer->session;
			peer_event  = janus_p2p_videocall_new_event("trickle");
			result = janus_p2p_videocall_result_object(peer_event);
			json_object_set_new(result, "username",  json_string(session->user->username));
			json_object_set_new(result, "completed", json_true());
			goto unlock;
		}
		if(candidate != NULL && !json_is_object(candidate)) {
			reply = janus_p2p_videocall_new_error(JANUS_P2P_VIDEOCALL_ERROR_INVALID_ELEMENT,
				"'candidate' must be an object");
			goto unlock;
		}
		if(candidates != NULL && !json_is_array(candidates)) {
			reply = janus_p2p_videocall_new_error(JANUS_P2P_VIDEOCALL_ERROR_INVALID_ELEMENT,
				"'candidates' must be an array");
			goto unlock;
		}
		peer_handle = session->user->peer->session;
		peer_event  = janus_p2p_videocall_new_event("trickle");
		result      = janus_p2p_videocall_result_object(peer_event);
		json_object_set_new(result, "username", json_string(session->user->username));
		if(candidate != NULL)
			json_object_set_new(result, "candidate",  json_deep_copy(candidate));
		if(candidates != NULL)
			json_object_set_new(result, "candidates", json_deep_copy(candidates));
		reply = janus_p2p_videocall_new_event("trickle");

	/* ------------------------------------------------------------------ */
	} else if(!strcasecmp(request, "hangup")) {
		const char *reason = json_string_value(json_object_get(message, "reason"));
		const char *hangup_reason = reason != NULL ? reason : "Explicit hangup";
		if(session->user == NULL) {
			reply = janus_p2p_videocall_new_error(JANUS_P2P_VIDEOCALL_ERROR_REGISTER_FIRST,
				"Register before hanging up");
			goto unlock;
		}
		reply = janus_p2p_videocall_new_event("hangup");
		json_object_set_new(janus_p2p_videocall_result_object(reply),
			"username", json_string(session->user->username));
		json_object_set_new(janus_p2p_videocall_result_object(reply),
			"reason", json_string(hangup_reason));
		janus_p2p_videocall_clear_call_locked(session->user, hangup_reason, &peer_handle, &peer_event);
		close_self_pc = TRUE;
		close_peer_pc = TRUE;

	/* ------------------------------------------------------------------ */
	} else {
		reply = janus_p2p_videocall_new_error(JANUS_P2P_VIDEOCALL_ERROR_INVALID_REQUEST,
			"Unknown request");
	}

unlock:
	g_mutex_unlock(&users_mutex);

	/* Arm the ringing timeout AFTER releasing the mutex (timer callback needs it) */
	if(arm_ringing_callee != NULL)
		janus_p2p_videocall_arm_ringing_timeout(arm_ringing_callee);

done:
	/* Close the caller's PC if hangup/reject was explicit */
	if(close_self_pc && gateway != NULL)
		gateway->close_pc(handle);

	/* Send reply to originator */
	if(reply != NULL) {
		janus_p2p_videocall_push_event(handle, transaction, reply, NULL);
		json_decref(reply);
		reply = NULL;
	}

	/* Forward event to peer (with optional JSEP) */
	if(peer_handle != NULL && peer_event != NULL) {
		int peer_push_result = janus_p2p_videocall_push_event(peer_handle, NULL, peer_event, peer_jsep);
		/*
		 * If we just forwarded the incoming-call event successfully, send
		 * a "ringing" notification back to the caller.
		 */
		if(emit_ringing && peer_push_result >= 0 && session != NULL && session->user != NULL) {
			self_event = janus_p2p_videocall_new_event("ringing");
			json_t *res = janus_p2p_videocall_result_object(self_event);
			if(res != NULL && session->user->peer != NULL)
				json_object_set_new(res, "username", json_string(session->user->peer->username));
		}
		if(close_peer_pc && gateway != NULL)
			gateway->close_pc(peer_handle);
	}

	/* Send ringing event to the caller */
	if(self_event != NULL) {
		janus_p2p_videocall_push_event(handle, NULL, self_event, NULL);
		json_decref(self_event);
	}

	g_free(normalized_username);
	g_free(normalized_peer_username);
	if(peer_event != NULL)  json_decref(peer_event);
	if(peer_jsep  != NULL)  json_decref(peer_jsep);

	return janus_plugin_result_new(JANUS_PLUGIN_OK_WAIT, NULL, NULL);
}
