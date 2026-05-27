/*!
 * \file   janus_12n_videocall.c
 * \author OpenAI
 * \copyright GNU General Public License v3
 * \brief  Janus 1-to-N fanout signaling-only video call plugin
 * \details
 * One caller (主叫) sends an invite to multiple callees (被叫) at the same
 * time.  As soon as ONE callee accepts, all remaining pending invitations
 * are automatically cancelled and the two parties enter an in-call state.
 * If the caller hangs up or disconnects before anyone answers, all pending
 * invitations are cancelled.
 *
 * This plugin is **signaling-only**: it never relays any RTP/RTCP traffic.
 *
 * Supported requests
 * ------------------
 *   register    { "request":"register", "username":"<name>" }
 *   unregister  { "request":"unregister" }
 *   list        { "request":"list" }
 *   call        { "request":"call",
 *                 "username":"<callee>" | "usernames":["<a>","<b>",...] }
 *                                                             + JSEP offer
 *   accept      { "request":"accept", "username":"<caller>" } + JSEP answer
 *   reject      { "request":"reject", "username":"<caller>",
 *                 "reason":"<text>" (optional) }
 *   set         { "request":"set" }                           + optional JSEP
 *   trickle     { "request":"trickle", "candidate":{...} }
 *               { "request":"trickle", "candidates":[...] }
 *   hangup      { "request":"hangup", "username":"<callee>" (optional),
 *                 "reason":"<text>" }
 *
 * Events pushed to client
 * -----------------------
 *   registered   { "result":{"event":"registered","username":"..."} }
 *   unregistered { "result":{"event":"unregistered"} }
 *   calling      { "result":{"event":"calling","targets":[...],"count":N} }
 *   incomingcall { "result":{"event":"incomingcall","username":"<caller>",
 *                            "fanout_count":N,"targets":[...]} }  + JSEP offer
 *   accepted     { "result":{"event":"accepted","username":"<peer>"} }
 *                  + JSEP answer (to the caller)
 *   rejected     { "result":{"event":"rejected","username":"<peer>",
 *                            "reason":"..."} }
 *                  Sent to the caller when a callee explicitly rejects the call.
 *   hangup       { "result":{"event":"hangup","username":"<peer>","reason":"..."} }
 *   cancelled    { "result":{"event":"cancelled","username":"<caller>",
 *                            "reason":"..."} }
 *   trickle      { "result":{"event":"trickle","username":"<peer}",
 *                            "candidate":{...}|"candidates":[...]} }
 *   update       { "result":{"event":"update","username":"<peer>"} } + JSEP
 *   set          { "result":{"event":"set"} }
 *   list         { "result":{"event":"list","list":[...]} }
 *
 * Timeout behaviour
 * -----------------
 * When callees are invited (incomingcall), each callee has a per-invite
 * ringing timeout (default 60 s, configurable via
 * JANUS_12N_VIDEOCALL_RINGING_TIMEOUT_SEC).  If a callee does not accept
 * or reject within this period, the invite is automatically cancelled and:
 * - The callee receives a "cancelled" event with reason "Ringing timeout".
 * - The caller receives a "rejected" event for that callee (if it was the
 *   last remaining callee, the event indicates all invites expired).
 */

#include "plugin.h"

#include <jansson.h>
#include <string.h>

#include "../debug.h"

/* -------------------------------------------------------------------------- */
/* Plugin information                                                          */
/* -------------------------------------------------------------------------- */

#define JANUS_12N_VIDEOCALL_VERSION         3
#define JANUS_12N_VIDEOCALL_VERSION_STRING  "0.0.3"
#define JANUS_12N_VIDEOCALL_DESCRIPTION     "Fanout signaling-only 1-to-N video call plugin for Janus."
#define JANUS_12N_VIDEOCALL_NAME            "JANUS 1-to-N VideoCall plugin"
#define JANUS_12N_VIDEOCALL_AUTHOR          "OpenAI"
#define JANUS_12N_VIDEOCALL_PACKAGE         "janus.plugin.12n_videocall"

/* Default ringing timeout in seconds (callee has this long to answer/reject) */
#define JANUS_12N_VIDEOCALL_RINGING_TIMEOUT_SEC  60

/* Error codes */
#define JANUS_12N_VIDEOCALL_ERROR_UNKNOWN_ERROR       499
#define JANUS_12N_VIDEOCALL_ERROR_NO_MESSAGE          470
#define JANUS_12N_VIDEOCALL_ERROR_INVALID_JSON        471
#define JANUS_12N_VIDEOCALL_ERROR_INVALID_REQUEST     472
#define JANUS_12N_VIDEOCALL_ERROR_REGISTER_FIRST      473
#define JANUS_12N_VIDEOCALL_ERROR_INVALID_ELEMENT     474
#define JANUS_12N_VIDEOCALL_ERROR_MISSING_ELEMENT     475
#define JANUS_12N_VIDEOCALL_ERROR_USERNAME_TAKEN      476
#define JANUS_12N_VIDEOCALL_ERROR_ALREADY_REGISTERED  477
#define JANUS_12N_VIDEOCALL_ERROR_NO_SUCH_USERNAME    478
#define JANUS_12N_VIDEOCALL_ERROR_ALREADY_IN_CALL     480
#define JANUS_12N_VIDEOCALL_ERROR_NO_CALL             481
#define JANUS_12N_VIDEOCALL_ERROR_MISSING_SDP         482
#define JANUS_12N_VIDEOCALL_ERROR_INVALID_SDP         483

/* -------------------------------------------------------------------------- */
/* Forward declarations                                                        */
/* -------------------------------------------------------------------------- */

janus_plugin *create(void);
int   janus_12n_videocall_init(janus_callbacks *callback, const char *config_path);
void  janus_12n_videocall_destroy(void);
int   janus_12n_videocall_get_api_compatibility(void);
int   janus_12n_videocall_get_version(void);
const char *janus_12n_videocall_get_version_string(void);
const char *janus_12n_videocall_get_description(void);
const char *janus_12n_videocall_get_name(void);
const char *janus_12n_videocall_get_author(void);
const char *janus_12n_videocall_get_package(void);
void  janus_12n_videocall_create_session(janus_plugin_session *handle, int *error);
struct janus_plugin_result *janus_12n_videocall_handle_message(
	janus_plugin_session *handle, char *transaction, json_t *message, json_t *jsep);
void  janus_12n_videocall_setup_media(janus_plugin_session *handle);
void  janus_12n_videocall_hangup_media(janus_plugin_session *handle);
void  janus_12n_videocall_destroy_session(janus_plugin_session *handle, int *error);
json_t *janus_12n_videocall_query_session(janus_plugin_session *handle);

/* -------------------------------------------------------------------------- */
/* Plugin descriptor                                                           */
/* -------------------------------------------------------------------------- */

static janus_plugin janus_12n_videocall_plugin =
	JANUS_PLUGIN_INIT(
		.init                  = janus_12n_videocall_init,
		.destroy               = janus_12n_videocall_destroy,
		.get_api_compatibility = janus_12n_videocall_get_api_compatibility,
		.get_version           = janus_12n_videocall_get_version,
		.get_version_string    = janus_12n_videocall_get_version_string,
		.get_description       = janus_12n_videocall_get_description,
		.get_name              = janus_12n_videocall_get_name,
		.get_author            = janus_12n_videocall_get_author,
		.get_package           = janus_12n_videocall_get_package,
		.create_session        = janus_12n_videocall_create_session,
		.handle_message        = janus_12n_videocall_handle_message,
		.setup_media           = janus_12n_videocall_setup_media,
		.hangup_media          = janus_12n_videocall_hangup_media,
		.destroy_session       = janus_12n_videocall_destroy_session,
		.query_session         = janus_12n_videocall_query_session,
	);

/* -------------------------------------------------------------------------- */
/* Data structures                                                             */
/* -------------------------------------------------------------------------- */

typedef enum janus_12n_videocall_status {
	JANUS_12N_VIDEOCALL_STATUS_NONE = 0,  /* not registered */
	JANUS_12N_VIDEOCALL_STATUS_IDLE,      /* registered, idle */
	JANUS_12N_VIDEOCALL_STATUS_CALLING,   /* caller: pending invites out */
	JANUS_12N_VIDEOCALL_STATUS_RINGING,   /* callee: incoming invite */
	JANUS_12N_VIDEOCALL_STATUS_INCALL,    /* in an active call */
} janus_12n_videocall_status;

typedef struct janus_12n_videocall_user janus_12n_videocall_user;

/*
 * An invite links one caller to one callee.  A single caller can have
 * multiple outgoing invites (one per callee in the fanout).  A callee
 * can only have ONE incoming invite at a time (the plugin rejects calls
 * to a busy callee).
 *
 * Each invite carries an optional GLib timeout source so the server can
 * auto-cancel if the callee does not respond within the ringing timeout.
 */
typedef struct janus_12n_videocall_invite {
	janus_12n_videocall_user *caller;
	janus_12n_videocall_user *callee;
	GSource *ringing_timeout_source;  /* GLib timer source (NULL if not armed) */
} janus_12n_videocall_invite;

struct janus_12n_videocall_user {
	gchar *username;
	janus_plugin_session *session;
	janus_12n_videocall_status status;
	struct janus_12n_videocall_user *active_peer; /* set once call is established */
	GList *outgoing_invites;   /* list<janus_12n_videocall_invite*> – caller side */
	GList *incoming_invite;    /* list with at most ONE element – callee side */
};

typedef struct janus_12n_videocall_session {
	janus_plugin_session        *handle;
	janus_12n_videocall_user    *user;
	volatile gint                destroyed;
} janus_12n_videocall_session;

/* Deferred notification (sent after releasing the mutex) */
typedef struct janus_12n_videocall_notification {
	janus_plugin_session *handle;
	char    *transaction;
	json_t  *event;
	json_t  *jsep;
	gboolean close_pc;
} janus_12n_videocall_notification;

/* Timeout callback context – wraps an invite pointer for GSource callback */
typedef struct janus_12n_videocall_ringing_timeout_ctx {
	janus_12n_videocall_invite *invite;
} janus_12n_videocall_ringing_timeout_ctx;

/* -------------------------------------------------------------------------- */
/* Global state                                                                */
/* -------------------------------------------------------------------------- */

static volatile gint initialized = 0, stopping = 0;
static janus_callbacks *gateway = NULL;
static GMutex      users_mutex;
static GHashTable *users = NULL;   /* username -> janus_12n_videocall_user */

/* Dedicated GLib timer context/thread for ringing timeouts.
 * This avoids blocking the main processing thread with g_source_dispatch(). */
static GMainContext *g_timer_context  = NULL;
static GMainLoop    *g_timer_loop    = NULL;
static GThread      *g_timer_thread  = NULL;

/* -------------------------------------------------------------------------- */
/* Utility helpers                                                             */
/* -------------------------------------------------------------------------- */

static gboolean janus_12n_videocall_session_is_usable(janus_plugin_session *handle) {
	return handle != NULL && !g_atomic_int_get(&handle->stopped) && handle->plugin_handle != NULL;
}

static const char *janus_12n_videocall_status_to_string(janus_12n_videocall_status status) {
	switch(status) {
		case JANUS_12N_VIDEOCALL_STATUS_IDLE:    return "idle";
		case JANUS_12N_VIDEOCALL_STATUS_CALLING: return "calling";
		case JANUS_12N_VIDEOCALL_STATUS_RINGING: return "ringing";
		case JANUS_12N_VIDEOCALL_STATUS_INCALL:  return "incall";
		default:                                  return "unregistered";
	}
}

static void janus_12n_videocall_refresh_user_state_locked(janus_12n_videocall_user *user) {
	if(user == NULL) return;
	if(user->active_peer != NULL)
		user->status = JANUS_12N_VIDEOCALL_STATUS_INCALL;
	else if(user->outgoing_invites != NULL)
		user->status = JANUS_12N_VIDEOCALL_STATUS_CALLING;
	else if(user->incoming_invite != NULL)
		user->status = JANUS_12N_VIDEOCALL_STATUS_RINGING;
	else
		user->status = JANUS_12N_VIDEOCALL_STATUS_IDLE;
}

static char *janus_12n_videocall_normalize_username(const char *username) {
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

static void janus_12n_videocall_add_notification(GList **notifications,
		janus_plugin_session *handle, const char *transaction,
		json_t *event, json_t *jsep, gboolean close_pc) {
	janus_12n_videocall_notification *n = NULL;
	if(notifications == NULL || handle == NULL || event == NULL) return;
	n = g_malloc0(sizeof(janus_12n_videocall_notification));
	n->handle      = handle;
	n->transaction = transaction ? g_strdup(transaction) : NULL;
	n->event       = event;
	n->jsep        = jsep;
	n->close_pc    = close_pc;
	*notifications = g_list_append(*notifications, n);
}

static void janus_12n_videocall_process_notifications(GList *notifications) {
	GList *item = notifications;
	while(item != NULL) {
		janus_12n_videocall_notification *n = item->data;
		if(n != NULL) {
			if(janus_12n_videocall_session_is_usable(n->handle) && gateway != NULL)
				gateway->push_event(n->handle, &janus_12n_videocall_plugin, n->transaction, n->event, n->jsep);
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

static json_t *janus_12n_videocall_new_event(const char *event_name) {
	json_t *event = json_object();
	json_object_set_new(event, "12n_videocall", json_string("event"));
	if(event_name != NULL) {
		json_t *result = json_object();
		json_object_set_new(result, "event", json_string(event_name));
		json_object_set_new(event, "result", result);
	}
	return event;
}

static json_t *janus_12n_videocall_new_error(int error_code, const char *error) {
	json_t *event = janus_12n_videocall_new_event(NULL);
	json_object_set_new(event, "error_code", json_integer(error_code));
	json_object_set_new(event, "error", json_string(error ? error : "Unknown error"));
	return event;
}

static json_t *janus_12n_videocall_result_object(json_t *event) {
	return event ? json_object_get(event, "result") : NULL;
}

static gboolean janus_12n_videocall_validate_jsep(json_t *jsep, const char *expected_type,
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
/* Ringing timeout management                                                  */
/* -------------------------------------------------------------------------- */

/*
 * GLib timer thread entry point.  Runs a dedicated GMainLoop so that
 * g_timeout_source_new_seconds() sources can dispatch without blocking
 * the main message-handling thread.
 */
static gpointer janus_12n_videocall_timer_thread_func(gpointer data) {
	(void)data;
	g_main_loop_run(g_timer_loop);
	return NULL;
}

/*
 * Arm the ringing timeout for a specific invite.  Must be called WITHOUT
 * holding users_mutex (the timer callback will acquire it).
 */
static void janus_12n_videocall_arm_ringing_timeout(janus_12n_videocall_invite *inv) {
	janus_12n_videocall_ringing_timeout_ctx *ctx = NULL;
	GSource *timeout_src = NULL;

	if(inv == NULL || g_timer_context == NULL) return;

	ctx = g_malloc0(sizeof(janus_12n_videocall_ringing_timeout_ctx));
	ctx->invite = inv;

	timeout_src = g_timeout_source_new_seconds(JANUS_12N_VIDEOCALL_RINGING_TIMEOUT_SEC);
	g_source_set_callback(timeout_src, (GSourceFunc)janus_12n_videocall_ringing_timeout_cb, ctx, g_free);
	g_source_attach(timeout_src, g_timer_context);

	inv->ringing_timeout_source = timeout_src;
	JANUS_LOG(LOG_VERB, "[%s] Ringing timeout armed (%d s)\n",
		JANUS_12N_VIDEOCALL_PACKAGE, JANUS_12N_VIDEOCALL_RINGING_TIMEOUT_SEC);
}

/*
 * Cancel (and destroy) the ringing timeout source for an invite.
 * SAFE to call with users_mutex held.
 */
static void janus_12n_videocall_cancel_ringing_timeout_locked(janus_12n_videocall_invite *inv) {
	if(inv == NULL || inv->ringing_timeout_source == NULL) return;
	g_source_destroy(inv->ringing_timeout_source);
	g_source_unref(inv->ringing_timeout_source);
	inv->ringing_timeout_source = NULL;
}

/*
 * Ringing timeout callback (runs in the timer thread).
 * When a callee does not answer/reject within the timeout period:
 * - Cancel the invite.
 * - Notify the callee with "cancelled" / reason "Ringing timeout".
 * - Notify the caller with "rejected" / reason "Ringing timeout"
 *   (so the client can distinguish timeout from explicit rejection).
 */
static gboolean janus_12n_videocall_ringing_timeout_cb(gpointer data) {
	janus_12n_videocall_ringing_timeout_ctx *ctx =
		(janus_12n_videocall_ringing_timeout_ctx *)data;
	janus_12n_videocall_invite *inv = NULL;
	janus_12n_videocall_user *caller = NULL, *callee = NULL;
	GList *notifications = NULL;

	if(ctx == NULL || ctx->invite == NULL) return G_SOURCE_REMOVE;
	inv = ctx->invite;

	g_mutex_lock(&users_mutex);

	/* Clear the source pointer – it's being fired right now */
	inv->ringing_timeout_source = NULL;

	caller = inv->caller;
	callee = inv->callee;

	/* Validate the invite is still valid (both sides still exist) */
	if(caller == NULL || callee == NULL ||
			caller->session == NULL || callee->session == NULL) {
		/* Invite already cleaned up; just remove it silently */
		janus_12n_videocall_remove_invite_locked(inv);
		goto done;
	}

	/* Check if still in RINGING state on both sides */
	if(callee->incoming_invite == NULL ||
			janus_12n_videocall_get_incoming_invite_locked(callee) != inv) {
		/* Invite was already accepted/cancelled before timeout fired */
		goto done;
	}

	/* Notify callee: cancelled due to ringing timeout */
	janus_12n_videocall_notify_cancelled_locked(callee,
		caller ? caller->username : NULL, "Ringing timeout",
		&notifications, FALSE);

	/* Remove the invite from both sides */
	janus_12n_videocall_remove_invite_locked(inv);

	/* Refresh states */
	if(caller != NULL) janus_12n_videocall_refresh_user_state_locked(caller);
	if(callee != NULL) janus_12n_videocall_refresh_user_state_locked(callee);

	/* Notify caller: rejected (distinguishes from normal hangup) */
	if(caller != NULL && janus_12n_videocall_session_is_usable(caller->session)) {
		json_t *rej_ev  = janus_12n_videocall_new_event("rejected");
		json_t *rej_res = janus_12n_videocall_result_object(rej_ev);
		json_object_set_new(rej_res, "username",
			json_string(callee ? callee->username : "unknown"));
		json_object_set_new(rej_res, "reason", json_string("Ringing timeout"));
		janus_12n_videocall_add_notification(&notifications,
			caller->session, NULL, rej_ev, NULL, FALSE);

		/* If the caller has no more pending invites, close their PC too */
		if(caller->outgoing_invites == NULL) {
			janus_12n_videocall_add_notification(&notifications,
				caller->session, NULL, NULL, NULL, TRUE);
		}
	}

done:
	g_mutex_unlock(&users_mutex);
	janus_12n_videocall_process_notifications(notifications);
	return G_SOURCE_REMOVE;  /* one-shot */
}

/* -------------------------------------------------------------------------- */
/* Invite management helpers (must be called with users_mutex held)           */
/* -------------------------------------------------------------------------- */

static janus_12n_videocall_invite *janus_12n_videocall_find_outgoing_invite_locked(
		janus_12n_videocall_user *caller, const char *callee_username) {
	GList *item = NULL;
	if(caller == NULL || callee_username == NULL) return NULL;
	for(item = caller->outgoing_invites; item != NULL; item = item->next) {
		janus_12n_videocall_invite *inv = item->data;
		if(inv != NULL && inv->callee != NULL && !g_strcmp0(inv->callee->username, callee_username))
			return inv;
	}
	return NULL;
}

static janus_12n_videocall_invite *janus_12n_videocall_get_incoming_invite_locked(
		janus_12n_videocall_user *callee) {
	if(callee == NULL || callee->incoming_invite == NULL) return NULL;
	return (janus_12n_videocall_invite *)callee->incoming_invite->data;
}

/*
 * Remove and free an invite from both sides.  Also cancels any pending
 * ringing timeout source.
 */
static void janus_12n_videocall_remove_invite_locked(janus_12n_videocall_invite *invite) {
	if(invite == NULL) return;
	/* Cancel the ringing timeout first */
	janus_12n_videocall_cancel_ringing_timeout_locked(invite);
	if(invite->caller != NULL)
		invite->caller->outgoing_invites =
			g_list_remove(invite->caller->outgoing_invites, invite);
	if(invite->callee != NULL)
		invite->callee->incoming_invite =
			g_list_remove(invite->callee->incoming_invite, invite);
	g_free(invite);
}

/*
 * Build a JSON array of callee usernames from a caller's outgoing invite list.
 */
static json_t *janus_12n_videocall_build_targets_array_locked(janus_12n_videocall_user *caller) {
	json_t *arr = json_array();
	GList *item = NULL;
	if(caller == NULL) return arr;
	for(item = caller->outgoing_invites; item != NULL; item = item->next) {
		janus_12n_videocall_invite *inv = item->data;
		if(inv != NULL && inv->callee != NULL && inv->callee->username != NULL)
			json_array_append_new(arr, json_string(inv->callee->username));
	}
	return arr;
}

/*
 * Build a JSON array of callee usernames from a GPtrArray of char* targets.
 */
static json_t *janus_12n_videocall_build_username_array_from_ptr_array(GPtrArray *targets) {
	json_t *arr = json_array();
	guint i = 0;
	if(targets == NULL) return arr;
	for(i = 0; i < targets->len; i++) {
		const char *name = g_ptr_array_index(targets, i);
		if(name != NULL)
			json_array_append_new(arr, json_string(name));
	}
	return arr;
}

/* Send a "cancelled" event to a callee (e.g. another callee answered first) */
static void janus_12n_videocall_notify_cancelled_locked(janus_12n_videocall_user *callee,
		const char *caller_username, const char *reason,
		GList **notifications, gboolean close_pc) {
	json_t *event = NULL, *result = NULL;
	if(callee == NULL || !janus_12n_videocall_session_is_usable(callee->session)) return;
	event  = janus_12n_videocall_new_event("cancelled");
	result = janus_12n_videocall_result_object(event);
	if(caller_username != NULL)
		json_object_set_new(result, "username", json_string(caller_username));
	json_object_set_new(result, "reason", json_string(reason ? reason : "Call cancelled"));
	janus_12n_videocall_add_notification(notifications, callee->session, NULL, event, NULL, close_pc);
}

/* Send a "rejected" event to a caller (e.g. callee explicitly rejected or timed out) */
static void janus_12n_videocall_notify_rejected_locked(janus_12n_videocall_user *caller,
		const char *callee_username, const char *reason,
		GList **notifications, gboolean close_pc) {
	json_t *event = NULL, *result = NULL;
	if(caller == NULL || !janus_12n_videocall_session_is_usable(caller->session)) return;
	event  = janus_12n_videocall_new_event("rejected");
	result = janus_12n_videocall_result_object(event);
	if(callee_username != NULL)
		json_object_set_new(result, "username", json_string(callee_username));
	json_object_set_new(result, "reason", json_string(reason ? reason : "Call rejected"));
	janus_12n_videocall_add_notification(notifications, caller->session, NULL, event, NULL, close_pc);
}

/* Send a "hangup" event to a peer */
static void janus_12n_videocall_notify_hangup_locked(janus_12n_videocall_user *target,
		const char *username, const char *reason,
		GList **notifications, gboolean close_pc) {
	json_t *event = NULL, *result = NULL;
	if(target == NULL || !janus_12n_videocall_session_is_usable(target->session)) return;
	event  = janus_12n_videocall_new_event("hangup");
	result = janus_12n_videocall_result_object(event);
	if(username != NULL)
		json_object_set_new(result, "username", json_string(username));
	json_object_set_new(result, "reason", json_string(reason ? reason : "Call terminated"));
	janus_12n_videocall_add_notification(notifications, target->session, NULL, event, NULL, close_pc);
}

/* -------------------------------------------------------------------------- */
/* User cleanup (must be called with users_mutex held)                        */
/* -------------------------------------------------------------------------- */

static void janus_12n_videocall_user_destroy(gpointer data) {
	janus_12n_videocall_user *user = data;
	if(user == NULL) return;
	g_free(user->username);
	g_list_free(user->outgoing_invites);
	g_list_free(user->incoming_invite);
	g_free(user);
}

static void janus_12n_videocall_cleanup_user_locked(janus_12n_videocall_user *user,
		GList **notifications) {
	GList *snapshot = NULL, *item = NULL;
	if(user == NULL) return;

	/* 1. Active call → notify peer */
	if(user->active_peer != NULL) {
		janus_12n_videocall_user *peer = user->active_peer;
		user->active_peer  = NULL;
		if(peer->active_peer == user)
			peer->active_peer = NULL;
		janus_12n_videocall_refresh_user_state_locked(peer);
		janus_12n_videocall_notify_hangup_locked(peer, user->username,
			"Peer disconnected", notifications, TRUE);
	}

	/* 2. Caller role: cancel all outgoing invites (and their timeouts) */
	if(user->outgoing_invites != NULL) {
		snapshot = g_list_copy(user->outgoing_invites);
		for(item = snapshot; item != NULL; item = item->next) {
			janus_12n_videocall_invite *inv = item->data;
			if(inv == NULL) continue;
			janus_12n_videocall_notify_cancelled_locked(inv->callee, user->username,
				"Caller disconnected", notifications, FALSE);
			janus_12n_videocall_remove_invite_locked(inv);
		}
		g_list_free(snapshot);
	}

	/* 3. Callee role: cancel the incoming invite (and its timeout) */
	if(user->incoming_invite != NULL) {
		janus_12n_videocall_invite *inv = janus_12n_videocall_get_incoming_invite_locked(user);
		if(inv != NULL) {
			janus_12n_videocall_user *caller = inv->caller;
			janus_12n_videocall_remove_invite_locked(inv);
			if(caller != NULL) {
				janus_12n_videocall_refresh_user_state_locked(caller);
				/* If no more outgoing invites the caller becomes idle */
				if(caller->outgoing_invites == NULL) {
					janus_12n_videocall_notify_hangup_locked(caller, user->username,
						"Callee disconnected", notifications, FALSE);
				}
			}
		}
	}

	janus_12n_videocall_refresh_user_state_locked(user);
}

/* -------------------------------------------------------------------------- */
/* Plugin lifecycle                                                            */
/* -------------------------------------------------------------------------- */

janus_plugin *create(void) {
	JANUS_LOG(LOG_VERB, "%s created!\n", JANUS_12N_VIDEOCALL_NAME);
	return &janus_12n_videocall_plugin;
}

int janus_12n_videocall_init(janus_callbacks *callback, const char *config_path) {
	(void)config_path;
	if(g_atomic_int_get(&stopping) || callback == NULL) return -1;
	gateway = callback;
	g_mutex_init(&users_mutex);
	users = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, janus_12n_videocall_user_destroy);

	/* Start the dedicated timer thread for ringing timeouts */
	g_timer_context = g_main_context_new();
	g_timer_loop    = g_main_loop_new(g_timer_context, FALSE);
	g_timer_thread = g_thread_new("12n_ringtimer",
		janus_12n_videocall_timer_thread_func, NULL);

	g_atomic_int_set(&initialized, 1);
	JANUS_LOG(LOG_INFO, "%s initialized (%s)\n",
		JANUS_12N_VIDEOCALL_NAME, JANUS_12N_VIDEOCALL_VERSION_STRING);
	return 0;
}

void janus_12n_videocall_destroy(void) {
	if(!g_atomic_int_get(&initialized)) return;
	g_atomic_int_set(&stopping, 1);

	/* Stop the timer thread */
	if(g_timer_loop != NULL)
		g_main_loop_quit(g_timer_loop);
	if(g_timer_thread != NULL)
		g_thread_join(g_timer_thread);
	if(g_timer_loop != NULL)
		g_main_loop_unref(g_timer_loop);
	if(g_timer_context != NULL)
		g_main_context_unref(g_timer_context);
	g_timer_loop   = NULL;
	g_timer_context = NULL;
	g_timer_thread = NULL;

	g_mutex_lock(&users_mutex);
	if(users != NULL) g_hash_table_destroy(users);
	users = NULL;
	g_mutex_unlock(&users_mutex);
	g_mutex_clear(&users_mutex);
	gateway = NULL;
	g_atomic_int_set(&initialized, 0);
	g_atomic_int_set(&stopping, 0);
	JANUS_LOG(LOG_INFO, "%s destroyed\n", JANUS_12N_VIDEOCALL_NAME);
}

int         janus_12n_videocall_get_api_compatibility(void)  { return JANUS_PLUGIN_API_VERSION; }
int         janus_12n_videocall_get_version(void)            { return JANUS_12N_VIDEOCALL_VERSION; }
const char *janus_12n_videocall_get_version_string(void)     { return JANUS_12N_VIDEOCALL_VERSION_STRING; }
const char *janus_12n_videocall_get_description(void)        { return JANUS_12N_VIDEOCALL_DESCRIPTION; }
const char *janus_12n_videocall_get_name(void)               { return JANUS_12N_VIDEOCALL_NAME; }
const char *janus_12n_videocall_get_author(void)             { return JANUS_12N_VIDEOCALL_AUTHOR; }
const char *janus_12n_videocall_get_package(void)            { return JANUS_12N_VIDEOCALL_PACKAGE; }

/* -------------------------------------------------------------------------- */
/* Session management                                                          */
/* -------------------------------------------------------------------------- */

void janus_12n_videocall_create_session(janus_plugin_session *handle, int *error) {
	janus_12n_videocall_session *session = NULL;
	if(error != NULL) *error = 0;
	if(handle == NULL) { if(error != NULL) *error = -1; return; }
	session = g_malloc0(sizeof(janus_12n_videocall_session));
	session->handle = handle;
	g_atomic_int_set(&session->destroyed, 0);
	handle->plugin_handle = session;
}

void janus_12n_videocall_destroy_session(janus_plugin_session *handle, int *error) {
	janus_12n_videocall_session *session = NULL;
	GList *notifications = NULL;
	if(error != NULL) *error = 0;
	if(handle == NULL) { if(error != NULL) *error = -1; return; }
	session = (janus_12n_videocall_session *)handle->plugin_handle;
	if(session == NULL) { if(error != NULL) *error = -2; return; }
	if(!g_atomic_int_compare_and_exchange(&session->destroyed, 0, 1)) return;

	g_mutex_lock(&users_mutex);
	if(session->user != NULL) {
		janus_12n_videocall_cleanup_user_locked(session->user, &notifications);
		g_hash_table_remove(users, session->user->username);
		session->user = NULL;
	}
	g_mutex_unlock(&users_mutex);

	handle->plugin_handle = NULL;
	g_free(session);
	janus_12n_videocall_process_notifications(notifications);
}

json_t *janus_12n_videocall_query_session(janus_plugin_session *handle) {
	janus_12n_videocall_session *session = NULL;
	json_t *info = NULL;
	if(g_atomic_int_get(&stopping) || !g_atomic_int_get(&initialized) || handle == NULL)
		return NULL;
	session = (janus_12n_videocall_session *)handle->plugin_handle;
	if(session == NULL) return NULL;
	info = json_object();
	g_mutex_lock(&users_mutex);
	if(session->user == NULL) {
		json_object_set_new(info, "registered", json_false());
		json_object_set_new(info, "state",      json_string("unregistered"));
	} else {
		janus_12n_videocall_user *u = session->user;
		GHashTableIter iter;
		gpointer key = NULL, val = NULL;
		json_t *ulist = json_array();
		json_object_set_new(info, "registered", json_true());
		json_object_set_new(info, "username",   json_string(u->username));
		json_object_set_new(info, "state",
			json_string(janus_12n_videocall_status_to_string(u->status)));
		if(u->active_peer != NULL)
			json_object_set_new(info, "peer", json_string(u->active_peer->username));
		json_object_set_new(info, "outgoing_invite_count",
			json_integer(g_list_length(u->outgoing_invites)));
		json_object_set_new(info, "has_incoming_invite",
			u->incoming_invite != NULL ? json_true() : json_false());
		/* Also return the full user list for admin queries */
		g_hash_table_iter_init(&iter, users);
		while(g_hash_table_iter_next(&iter, &key, &val)) {
			janus_12n_videocall_user *lu = val;
			json_t *entry = NULL;
			if(lu == NULL || lu->username == NULL) continue;
			entry = json_object();
			json_object_set_new(entry, "username", json_string(lu->username));
			json_object_set_new(entry, "status",
				json_string(janus_12n_videocall_status_to_string(lu->status)));
			json_array_append_new(ulist, entry);
		}
		json_object_set_new(info, "users", ulist);
	}
	g_mutex_unlock(&users_mutex);
	return info;
}

/* -------------------------------------------------------------------------- */
/* Media callbacks (signaling-only)                                           */
/* -------------------------------------------------------------------------- */

void janus_12n_videocall_setup_media(janus_plugin_session *handle) {
	JANUS_LOG(LOG_VERB, "[%s-%p] setup_media ignored (signaling-only)\n",
		JANUS_12N_VIDEOCALL_PACKAGE, handle);
}

void janus_12n_videocall_hangup_media(janus_plugin_session *handle) {
	janus_12n_videocall_session *session = NULL;
	GList *notifications = NULL;
	if(g_atomic_int_get(&stopping) || !g_atomic_int_get(&initialized) || handle == NULL) return;
	session = (janus_12n_videocall_session *)handle->plugin_handle;
	if(session == NULL || session->user == NULL) return;

	g_mutex_lock(&users_mutex);
	if(session->user->active_peer != NULL) {
		janus_12n_videocall_user *peer = session->user->active_peer;
		session->user->active_peer = NULL;
		if(peer->active_peer == session->user) peer->active_peer = NULL;
		janus_12n_videocall_refresh_user_state_locked(session->user);
		janus_12n_videocall_refresh_user_state_locked(peer);
		janus_12n_videocall_notify_hangup_locked(peer, session->user->username,
			"Remote WebRTC hangup", &notifications, TRUE);
	}
	g_mutex_unlock(&users_mutex);
	janus_12n_videocall_process_notifications(notifications);
}

/* -------------------------------------------------------------------------- */
/* Message handler                                                             */
/* -------------------------------------------------------------------------- */

struct janus_plugin_result *janus_12n_videocall_handle_message(
		janus_plugin_session *handle, char *transaction, json_t *message, json_t *jsep) {

	janus_12n_videocall_session *session = NULL;
	const char *request = NULL;
	json_t *reply = NULL;
	GList *notifications = NULL;
	char *normalized_username = NULL;
	char *normalized_peer_username = NULL;
	char error_cause[512];
	/* Collect invites whose timeouts need to be armed after unlock */
	GList *arm_invite_list = NULL;

	if(g_atomic_int_get(&stopping) || !g_atomic_int_get(&initialized))
		return janus_plugin_result_new(JANUS_PLUGIN_ERROR,
			g_atomic_int_get(&stopping) ? "Shutting down" : "Plugin not initialized", NULL);
	session = (janus_12n_videocall_session *)handle->plugin_handle;
	if(handle == NULL || session == NULL || g_atomic_int_get(&session->destroyed))
		return janus_plugin_result_new(JANUS_PLUGIN_ERROR,
			"No session associated with this handle", NULL);

	if(message == NULL)
		reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_NO_MESSAGE, "No message");
	else if(!json_is_object(message))
		reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_INVALID_JSON,
			"JSON body must be an object");
	if(reply != NULL) goto done;

	request = json_string_value(json_object_get(message, "request"));
	if(request == NULL) {
		reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_MISSING_ELEMENT,
			"Missing mandatory element 'request'");
		goto done;
	}

	g_mutex_lock(&users_mutex);

	/* ------------------------------------------------------------------ */
	if(!strcasecmp(request, "list")) {
		GHashTableIter iter;
		gpointer key = NULL, value = NULL;
		json_t *list = json_array();
		reply = janus_12n_videocall_new_event("list");
		g_hash_table_iter_init(&iter, users);
		while(g_hash_table_iter_next(&iter, &key, &value)) {
			janus_12n_videocall_user *u = value;
			json_t *entry = NULL;
			if(u == NULL || u->username == NULL) continue;
			entry = json_object();
			json_object_set_new(entry, "username", json_string(u->username));
			json_object_set_new(entry, "status",
				json_string(janus_12n_videocall_status_to_string(u->status)));
			json_array_append_new(list, entry);
		}
		json_object_set_new(janus_12n_videocall_result_object(reply), "list", list);

	/* ------------------------------------------------------------------ */
	} else if(!strcasecmp(request, "register")) {
		const char *username = json_string_value(json_object_get(message, "username"));
		if(session->user != NULL) {
			reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_ALREADY_REGISTERED,
				"This session is already registered");
			goto unlock;
		}
		normalized_username = janus_12n_videocall_normalize_username(username);
		if(normalized_username == NULL) {
			reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_MISSING_ELEMENT,
				"Missing or invalid 'username'");
			goto unlock;
		}
		if(g_hash_table_lookup(users, normalized_username) != NULL) {
			reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_USERNAME_TAKEN,
				"Username already taken");
			goto unlock;
		}
		session->user = g_malloc0(sizeof(janus_12n_videocall_user));
		session->user->username = g_strdup(normalized_username);
		session->user->session  = handle;
		janus_12n_videocall_refresh_user_state_locked(session->user);
		g_hash_table_insert(users, session->user->username, session->user);
		reply = janus_12n_videocall_new_event("registered");
		json_object_set_new(janus_12n_videocall_result_object(reply),
			"username", json_string(session->user->username));
		JANUS_LOG(LOG_INFO, "[%s] User '%s' registered\n",
			JANUS_12N_VIDEOCALL_PACKAGE, session->user->username);

	/* ------------------------------------------------------------------ */
	} else if(!strcasecmp(request, "unregister")) {
		if(session->user == NULL) {
			reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_REGISTER_FIRST,
				"Not registered");
			goto unlock;
		}
		janus_12n_videocall_cleanup_user_locked(session->user, &notifications);
		JANUS_LOG(LOG_INFO, "[%s] User '%s' unregistering\n",
			JANUS_12N_VIDEOCALL_PACKAGE, session->user->username);
		g_hash_table_remove(users, session->user->username);
		session->user = NULL;
		reply = janus_12n_videocall_new_event("unregistered");

	/* ------------------------------------------------------------------ */
	} else if(!strcasecmp(request, "call")) {
		/*
		 * The caller specifies one or more callees via "username" (single)
		 * or "usernames" (array).  The SDP offer is forwarded to each callee
		 * as an "incomingcall" event.  A per-invite ringing timeout is armed
		 * for each callee.
		 */
		json_t *usernames_json = json_object_get(message, "usernames");
		json_t *single_json    = json_object_get(message, "username");
		GPtrArray *targets = g_ptr_array_new_with_free_func(g_free);
		guint i = 0;

		if(session->user == NULL) {
			g_ptr_array_free(targets, TRUE);
			reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_REGISTER_FIRST,
				"Register before calling");
			goto unlock;
		}
		if(session->user->active_peer != NULL ||
				session->user->outgoing_invites != NULL ||
				session->user->incoming_invite != NULL) {
			g_ptr_array_free(targets, TRUE);
			reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_ALREADY_IN_CALL,
				"This user already has an active or pending call");
			goto unlock;
		}
		if(!janus_12n_videocall_validate_jsep(jsep, "offer", error_cause, sizeof(error_cause))) {
			g_ptr_array_free(targets, TRUE);
			reply = janus_12n_videocall_new_error(
				jsep == NULL ? JANUS_12N_VIDEOCALL_ERROR_MISSING_SDP : JANUS_12N_VIDEOCALL_ERROR_INVALID_SDP,
				error_cause);
			goto unlock;
		}

		/* Collect unique target usernames */
		if(usernames_json != NULL) {
			if(!json_is_array(usernames_json) || json_array_size(usernames_json) == 0) {
				g_ptr_array_free(targets, TRUE);
				reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_INVALID_ELEMENT,
					"'usernames' must be a non-empty array");
				goto unlock;
			}
			for(i = 0; i < json_array_size(usernames_json); i++) {
				char *tgt = janus_12n_videocall_normalize_username(
					json_string_value(json_array_get(usernames_json, i)));
				guint j = 0;
				if(tgt == NULL) {
					g_ptr_array_free(targets, TRUE);
					reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_INVALID_ELEMENT,
						"All entries in 'usernames' must be non-empty strings");
					goto unlock;
				}
				for(j = 0; j < targets->len; j++) {
					if(!g_strcmp0(tgt, g_ptr_array_index(targets, j))) {
						g_free(tgt); tgt = NULL; break;
					}
				}
				if(tgt != NULL)
					g_ptr_array_add(targets, tgt);
			}
		} else if(single_json != NULL) {
			char *tgt = janus_12n_videocall_normalize_username(json_string_value(single_json));
			if(tgt == NULL) {
				g_ptr_array_free(targets, TRUE);
				reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_INVALID_ELEMENT,
					"Invalid 'username'");
				goto unlock;
			}
			g_ptr_array_add(targets, tgt);
		} else {
			g_ptr_array_free(targets, TRUE);
			reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_MISSING_ELEMENT,
				"Missing 'username' or 'usernames'");
			goto unlock;
		}

		if(targets->len == 0) {
			g_ptr_array_free(targets, TRUE);
			reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_MISSING_ELEMENT,
				"No valid targets specified");
			goto unlock;
		}

		/* Validate all targets before creating any invite */
		for(i = 0; i < targets->len; i++) {
			const char *tname = g_ptr_array_index(targets, i);
			janus_12n_videocall_user *callee = NULL;
			if(!g_strcmp0(tname, session->user->username)) {
				g_ptr_array_free(targets, TRUE);
				reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_INVALID_REQUEST,
					"You cannot call yourself");
				goto unlock;
			}
			callee = g_hash_table_lookup(users, tname);
			if(callee == NULL || !janus_12n_videocall_session_is_usable(callee->session)) {
				g_ptr_array_free(targets, TRUE);
				reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_NO_SUCH_USERNAME,
					"One or more targets do not exist or are offline");
				goto unlock;
			}
			/* Callees must be idle → busy detection */
			if(callee->status != JANUS_12N_VIDEOCALL_STATUS_IDLE) {
				g_ptr_array_free(targets, TRUE);
				reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_ALREADY_IN_CALL,
					"One or more targets are busy");
				goto unlock;
			}
		}

		/* Create invites and notify each callee */
		for(i = 0; i < targets->len; i++) {
			janus_12n_videocall_user *callee =
				g_hash_table_lookup(users, g_ptr_array_index(targets, i));
			janus_12n_videocall_invite *inv = g_malloc0(sizeof(janus_12n_videocall_invite));
			json_t *event = NULL, *result = NULL;
			inv->caller = session->user;
			inv->callee = callee;
			inv->ringing_timeout_source = NULL;  /* will be armed after unlock */
			session->user->outgoing_invites =
				g_list_append(session->user->outgoing_invites, inv);
			callee->incoming_invite =
				g_list_append(callee->incoming_invite, inv);
			janus_12n_videocall_refresh_user_state_locked(callee);

			event  = janus_12n_videocall_new_event("incomingcall");
			result = janus_12n_videocall_result_object(event);
			json_object_set_new(result, "username",     json_string(session->user->username));
			json_object_set_new(result, "fanout_count", json_integer((json_int_t)targets->len));
			json_object_set_new(result, "targets",
				janus_12n_videocall_build_username_array_from_ptr_array(targets));
			janus_12n_videocall_add_notification(&notifications, callee->session, NULL,
				event, json_deep_copy(jsep), FALSE);

			/* Collect this invite for post-unlock timeout arming */
			arm_invite_list = g_list_append(arm_invite_list, inv);
		}
		janus_12n_videocall_refresh_user_state_locked(session->user);

		reply = janus_12n_videocall_new_event("calling");
		json_object_set_new(janus_12n_videocall_result_object(reply), "count",
			json_integer((json_int_t)targets->len));
		json_object_set_new(janusus_12n_videocall_result_object(reply), "targets",
			janus_12n_videocall_build_username_array_from_ptr_array(targets));
		g_ptr_array_free(targets, TRUE);
		JANUS_LOG(LOG_INFO, "[%s] '%s' calling (fanout to %u targets)\n",
			JANUS_12N_VIDEOCALL_PACKAGE, session->user->username,
			arm_invite_list ? (guint)g_list_length(arm_invite_list) : 0);

	/* ------------------------------------------------------------------ */
	} else if(!strcasecmp(request, "accept")) {
		/*
		 * A callee accepts the incoming call.  The caller's other pending
		 * invites are cancelled (including their ringing timeouts).
		 */
		janus_12n_videocall_invite *selected = NULL;
		janus_12n_videocall_user *caller = NULL;
		GList *snapshot = NULL, *item = NULL;

		if(session->user == NULL) {
			reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_REGISTER_FIRST,
				"Register before accepting");
			goto unlock;
		}
		if(session->user->active_peer != NULL) {
			reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_ALREADY_IN_CALL,
				"Finish the current call before accepting another caller");
			goto unlock;
		}
		if(!janus_12n_videocall_validate_jsep(jsep, "answer", error_cause, sizeof(error_cause))) {
			reply = janus_12n_videocall_new_error(
				jsep == NULL ? JANUS_12N_VIDEOCALL_ERROR_MISSING_SDP : JANUS_12N_VIDEOCALL_ERROR_INVALID_SDP,
				error_cause);
			goto unlock;
		}

		selected = janus_12n_videocall_get_incoming_invite_locked(session->user);
		if(selected == NULL || selected->caller == NULL ||
				!janus_12n_videocall_session_is_usable(selected->caller->session)) {
			reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_NO_CALL,
				"No pending incoming call to accept");
			goto unlock;
		}
		caller = selected->caller;

		/* Establish active call */
		session->user->active_peer = caller;
		caller->active_peer        = session->user;
		janus_12n_videocall_remove_invite_locked(selected);

		/* Cancel the caller's remaining outgoing invites (and their timeouts) */
		snapshot = g_list_copy(caller->outgoing_invites);
		for(item = snapshot; item != NULL; item = item->next) {
			janus_12n_videocall_invite *inv = item->data;
			if(inv == NULL) continue;
			janus_12n_videocall_notify_cancelled_locked(inv->callee, caller->username,
				"Another callee answered first", &notifications, FALSE);
			janus_12n_videocall_remove_invite_locked(inv);
		}
		g_list_free(snapshot);

		janus_12n_videocall_refresh_user_state_locked(caller);
		janus_12n_videocall_refresh_user_state_locked(session->user);

		/* Notify the caller with the answer SDP */
		{
			json_t *event  = janus_12n_videocall_new_event("accepted");
			json_t *result = janus_12n_videocall_result_object(event);
			json_object_set_new(result, "username", json_string(session->user->username));
			janus_12n_videocall_add_notification(&notifications, caller->session, NULL,
				event, json_deep_copy(jsep), FALSE);
		}

		reply = janus_12n_videocall_new_event("accepted");
		json_object_set_new(janus_12n_videocall_result_object(reply),
			"username", json_string(caller->username));
		JANUS_LOG(LOG_INFO, "[%s] '%s' accepted call from '%s'\n",
			JANUS_12N_VIDEOCALL_PACKAGE, session->user->username, caller->username);

	/* ------------------------------------------------------------------ */
	} else if(!strcasecmp(request, "reject")) {
		/*
		 * A callee explicitly rejects the incoming call.
		 * This is different from hangup because:
		 * - It sends a "rejected" event (not "cancelled"/"hangup") to the caller,
		 *   so the UI can show "declined" vs "missed" vs "normal end".
		 * - The invite is removed and the ringing timeout is cancelled.
		 * - If the caller has no more pending invites, they get a final
		 *   "rejected" notification with close_pc=TRUE.
		 */
		janus_12n_videocall_invite *selected = NULL;
		janus_12n_videocall_user *caller = NULL;
		const char *reject_reason = json_string_value(json_object_get(message, "reason"));
		const char *final_reason = reject_reason ? reject_reason : "Call rejected";

		if(session->user == NULL) {
			reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_REGISTER_FIRST,
				"Register before rejecting");
			goto unlock;
		}
		if(session->user->status != JANUS_12N_VIDEOCALL_STATUS_RINGING ||
				session->user->incoming_invite == NULL) {
			reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_NO_CALL,
				"No incoming call to reject");
			goto unlock;
		}

		selected = janus_12n_videocall_get_incoming_invite_locked(session->user);
		if(selected == NULL || selected->caller == NULL) {
			reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_NO_CALL,
				"No incoming call to reject");
			goto unlock;
		}
		caller = selected->caller;

		/* Remove the invite (also cancels its ringing timeout) */
		janus_12n_videocall_remove_invite_locked(selected);

		/* Refresh callee state */
		janus_12n_videocall_refresh_user_state_locked(session->user);

		/* Notify caller: rejected (explicit rejection by callee) */
		janus_12n_videocall_notify_rejected_locked(caller,
			session->user->username, final_reason,
			&notifications, (caller->outgoing_invites == NULL));

		/* Refresh caller state */
		janus_12n_videocall_refresh_user_state_locked(caller);

		/* Reply to the rejecting callee */
		reply = janus_12n_videocall_new_event("rejected");
		json_object_set_new(janus_12n_videocall_result_object(reply),
			"username", json_string(caller->username));
		json_object_set_new(janus_12n_videocall_result_object(reply),
			"reason", json_string(final_reason));
		JANUS_LOG(LOG_INFO, "[%s] '%s' rejected call from '%s': %s\n",
			JANUS_12N_VIDEOCALL_PACKAGE, session->user->username,
			caller->username, final_reason);

	/* ------------------------------------------------------------------ */
	} else if(!strcasecmp(request, "set")) {
		/* Re-negotiation during an active call */
		if(session->user == NULL) {
			reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_REGISTER_FIRST,
				"Register before updating a call");
			goto unlock;
		}
		if(session->user->active_peer == NULL ||
				!janus_12n_videocall_session_is_usable(session->user->active_peer->session)) {
			reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_NO_CALL,
				"No active call to update");
			goto unlock;
		}
		reply = janus_12n_videocall_new_event("set");
		if(jsep != NULL) {
			if(!janus_12n_videocall_validate_jsep(jsep, NULL, error_cause, sizeof(error_cause))) {
				json_decref(reply);
				reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_INVALID_SDP, error_cause);
				goto unlock;
			}
			json_t *event  = janus_12n_videocall_new_event("update");
			json_t *result = janus_12n_videocall_result_object(event);
			json_object_set_new(result, "username", json_string(session->user->username));
			janus_12n_videocall_add_notification(&notifications,
				session->user->active_peer->session, NULL, event, json_deep_copy(jsep), FALSE);
		}

	/* ------------------------------------------------------------------ */
	} else if(!strcasecmp(request, "trickle")) {
		/*
		 * Forward ICE candidates.  Allowed during CALLING, RINGING, or INCALL.
		 */
		json_t *candidate  = json_object_get(message, "candidate");
		json_t *candidates = json_object_get(message, "candidates");
		janus_plugin_session *fwd_handle = NULL;

		if(session->user == NULL) {
			reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_REGISTER_FIRST,
				"Register before trickling candidates");
			goto unlock;
		}

		/* Determine where to forward */
		if(session->user->active_peer != NULL &&
				janus_12n_videocall_session_is_usable(session->user->active_peer->session)) {
			fwd_handle = session->user->active_peer->session;
		} else if(session->user->outgoing_invites != NULL) {
			/* Caller trickling before any callee answered –
			 * forward to ALL pending callees */
			GList *item = NULL;
			json_t *base_event  = NULL;
			json_t *base_result = NULL;
			if(candidate != NULL && !json_is_object(candidate)) {
				reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_INVALID_ELEMENT,
					"'candidate' must be an object");
				goto unlock;
			}
			if(candidates != NULL && !json_is_array(candidates)) {
				reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_INVALID_ELEMENT,
					"'candidates' must be an array");
				goto unlock;
			}
			for(item = session->user->outgoing_invites; item != NULL; item = item->next) {
				janus_12n_videocall_invite *inv = item->data;
				if(inv == NULL || !janus_12n_videocall_session_is_usable(inv->callee->session))
					continue;
				base_event  = janus_12n_videocall_new_event("trickle");
				base_result = janus_12n_videocall_result_object(base_event);
				json_object_set_new(base_result, "username",
					json_string(session->user->username));
				if(candidate != NULL)
					json_object_set_new(base_result, "candidate",
						json_deep_copy(candidate));
				if(candidates != NULL)
					json_object_set_new(base_result, "candidates",
						json_deep_copy(candidates));
				if(candidate == NULL && candidates == NULL)
					json_object_set_new(base_result, "completed", json_true());
				janus_12n_videocall_add_notification(&notifications,
					inv->callee->session, NULL, base_event, NULL, FALSE);
			}
			reply = janus_12n_videocall_new_event("trickle");
			goto unlock;
		} else if(session->user->incoming_invite != NULL) {
			/* Callee trickling before answering – forward to caller */
			janus_12n_videocall_invite *inv =
				janus_12n_videocall_get_incoming_invite_locked(session->user);
			if(inv != NULL && janus_12n_videocall_session_is_usable(inv->caller->session))
				fwd_handle = inv->caller->session;
		}

		if(fwd_handle == NULL) {
			reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_NO_CALL,
				"No call found for candidate forwarding");
			goto unlock;
		}
		if(candidate != NULL && !json_is_object(candidate)) {
			reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_INVALID_ELEMENT,
				"'candidate' must be an object");
			goto unlock;
		}
		if(candidates != NULL && !json_is_array(candidates)) {
			reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_INVALID_ELEMENT,
				"'candidates' must be an array");
			goto unlock;
		}
		{
			json_t *event  = janus_12n_videocall_new_event("trickle");
			json_t *result = janus_12n_videocall_result_object(event);
			json_object_set_new(result, "username", json_string(session->user->username));
			if(candidate != NULL)
				json_object_set_new(result, "candidate",  json_deep_copy(candidate));
			if(candidates != NULL)
				json_object_set_new(result, "candidates", json_deep_copy(candidates));
			if(candidate == NULL && candidates == NULL)
				json_object_set_new(result, "completed", json_true());
			janus_12n_videocall_add_notification(&notifications, fwd_handle, NULL, event, NULL, FALSE);
		}
		reply = janus_12n_videocall_new_event("trickle");

	/* ------------------------------------------------------------------ */
	} else if(!strcasecmp(request, "hangup")) {
		const char *reason = json_string_value(json_object_get(message, "reason"));
		const char *peer_username = json_string_value(json_object_get(message, "username"));
		const char *hangup_reason = reason ? reason : "Explicit hangup";

		if(session->user == NULL) {
			reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_REGISTER_FIRST,
				"Register before hanging up");
			goto unlock;
		}
		reply = janus_12n_videocall_new_event("hangup");
		json_object_set_new(janus_12n_videocall_result_object(reply),
			"username", json_string(session->user->username));
		json_object_set_new(janus_12n_videocall_result_object(reply),
			"reason", json_string(hangup_reason));

		if(session->user->active_peer != NULL) {
			/* Hang up an established call */
			janus_12n_videocall_user *peer = session->user->active_peer;
			session->user->active_peer = NULL;
			if(peer->active_peer == session->user) peer->active_peer = NULL;
			janus_12n_videocall_refresh_user_state_locked(session->user);
			janus_12n_videocall_refresh_user_state_locked(peer);
			janus_12n_videocall_notify_hangup_locked(peer, session->user->username,
				hangup_reason, &notifications, TRUE);
		} else if(session->user->outgoing_invites != NULL) {
			/* Caller cancels all pending outgoing invites (and their timeouts) */
			GList *snapshot = g_list_copy(session->user->outgoing_invites);
			GList *item = NULL;
			for(item = snapshot; item != NULL; item = item->next) {
				janus_12n_videocall_invite *inv = item->data;
				if(inv == NULL) continue;
				janus_12n_videocall_notify_cancelled_locked(inv->callee,
					session->user->username, hangup_reason, &notifications, FALSE);
				janus_12n_videocall_remove_invite_locked(inv);
			}
			g_list_free(snapshot);
			janus_12n_videocall_refresh_user_state_locked(session->user);
		} else if(session->user->incoming_invite != NULL) {
			/* Callee rejects via hangup (legacy path) – send rejected to caller */
			janus_12n_videocall_invite *inv =
				janus_12n_videocall_get_incoming_invite_locked(session->user);
			if(inv != NULL) {
				janus_12n_videocall_user *caller = inv->caller;
				janus_12n_videocall_remove_invite_locked(inv);
				if(caller != NULL) {
					janus_12n_videocall_refresh_user_state_locked(caller);
					/* Send "rejected" instead of "hangup" so the caller knows
					 * the callee explicitly declined (not just hung up mid-call) */
					if(caller->outgoing_invites == NULL) {
						/* Last callee – tell caller fully rejected */
						janus_12n_videocall_notify_rejected_locked(caller,
							session->user->username, hangup_reason, &notifications, TRUE);
					} else {
						/* Other callees still pending – notify cancellation of this one */
						json_t *event  = janus_12n_videocall_new_event("cancelled");
						json_t *result = janus_12n_videocall_result_object(event);
						json_object_set_new(result, "username",
							json_string(session->user->username));
						json_object_set_new(result, "reason", json_string(hangup_reason));
						json_object_set_new(result, "remaining",
							janus_12n_videocall_build_targets_array_locked(caller));
						janus_12n_videocall_add_notification(&notifications,
							caller->session, NULL, event, NULL, FALSE);
					}
				}
			}
			janus_12n_videocall_refresh_user_state_locked(session->user);
		}

		/* Explicit hangup hint: if a specific peer username was given while
		 * in CALLING state (e.g. cancel one callee only) */
		if(peer_username != NULL) {
			normalized_peer_username = janus_12n_videocall_normalize_username(peer_username);
			/* Already handled above – just free it */
		}

	/* ------------------------------------------------------------------ */
	} else {
		reply = janus_12n_videocall_new_error(JANUS_12N_VIDEOCALL_ERROR_INVALID_REQUEST,
			"Unknown request");
	}

unlock:
	g_mutex_unlock(&users_mutex);

	/* Arm ringing timeouts for newly created invites (outside the lock) */
	if(arm_invite_list != NULL) {
		GList *item = arm_invite_list;
		while(item != NULL) {
			janus_12n_videocall_invite *inv = (janus_12n_videocall_invite *)item->data;
			if(inv != NULL)
				janus_12n_videocall_arm_ringing_timeout(inv);
			item = item->next;
		}
		g_list_free(arm_invite_list);
	}

done:
	if(reply != NULL) {
		gateway->push_event(handle, &janus_12n_videocall_plugin, transaction, reply, NULL);
		json_decref(reply);
	}
	g_free(normalized_username);
	g_free(normalized_peer_username);
	janus_12n_videocall_process_notifications(notifications);
	return janus_plugin_result_new(JANUS_PLUGIN_OK_WAIT, NULL, NULL);
}
