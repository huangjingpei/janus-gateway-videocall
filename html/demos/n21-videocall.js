/* N-to-1 Queued Video Call Demo */
/* global Janus, $, adapter, server, iceServers, opaqueId */

var janus = null;
var n21Handle = null;
var opaqueId = "n21queue-" + Janus.randomString(12);

var myUsername = null;
var myRole = null; /* "caller" | "callee" */
var currentPeer = null;
var callState = "idle";
var refreshTimer = null;

/* Incoming call (callee side, when idle and a caller calls me) */
var incomingCaller = null;
var incomingOffer = null;
var incomingPosition = null;

/* Queue (callee side) */
var queueEntries = [];  /* [{username, position}] */
var selectedQueueUsername = null;

/* Caller side: my queue status */
var myPosition = null;
var myQueueLength = null;

/* WebRTC */
var pc = null;
var localStream = null;
var remoteStream = null;
var pendingCandidates = [];
var localMediaKey = null;
var lastUsers = [];

/* ---------- helpers ---------- */
function logEvent(msg) {
	var ts = new Date().toLocaleTimeString();
	var panel = $("#event-log").get(0);
	$("#event-log").text($("#event-log").text() + "[" + ts + "] " + msg + "\n");
	if (panel) panel.scrollTop = panel.scrollHeight;
}

function setBadgeText(sel, val, cls) {
	$(sel).removeClass("bg-secondary bg-primary bg-success bg-info bg-warning bg-danger text-dark")
		.addClass(cls || "bg-secondary").text(val);
}

function setCallState(st) {
	callState = st;
	var cls = "bg-secondary";
	if (st === "calling")       cls = "bg-primary";
	else if (st === "ringing")  cls = "bg-warning text-dark";
	else if (st === "connecting") cls = "bg-info";
	else if (st === "incall")   cls = "bg-success";
	else if (st === "error")    cls = "bg-danger";
	setBadgeText("#call-state", st, cls);
	updateButtons();
}

function setPeerConnectionState(st) {
	var cls = "bg-secondary";
	if (st === "connecting") cls = "bg-info";
	else if (st === "connected")  cls = "bg-success";
	else if (st === "failed" || st === "closed") cls = "bg-danger";
	setBadgeText("#pc-state", st, cls);
}

function setCurrentPeer(p) { currentPeer = p || null; $("#current-peer").text(currentPeer || "none"); }
function setLastSignal(v) { $("#last-signal").text(v || "none"); }
function normalizeUsername(v) { return (v || "").trim(); }

function getMode() { return $("#call-mode").val(); }
function wantsAudio() { return $("#enable-audio").is(":checked"); }
function wantsVideo() { return $("#enable-video").is(":checked"); }
function canSendMedia() { return getMode() !== "recvonly" && (wantsAudio() || wantsVideo()); }
function localMediaConstraints() {
	if (getMode() === "recvonly") return { audio: false, video: false };
	return { audio: wantsAudio(), video: wantsVideo() };
}
function localMediaFingerprint() { return JSON.stringify(localMediaConstraints()); }

/* ---------- video / PC helpers ---------- */
function updateVideoElements() {
	var lv = $("#localvideo").get(0), rv = $("#remotevideo").get(0);
	if (localStream && localStream.getTracks().length > 0) {
		lv.srcObject = localStream;
		$("#local-placeholder").addClass("hide");
		$("#localvideo").removeClass("hide");
	} else {
		lv.srcObject = null;
		$("#localvideo").addClass("hide");
		$("#local-placeholder").removeClass("hide");
	}
	if (remoteStream && remoteStream.getTracks().length > 0) {
		rv.srcObject = remoteStream;
		$("#remote-placeholder").addClass("hide");
		$("#remotevideo").removeClass("hide");
	} else {
		rv.srcObject = null;
		$("#remotevideo").addClass("hide");
		$("#remote-placeholder").removeClass("hide");
	}
}

function stopStream(s) { if (s) s.getTracks().forEach(function (t) { t.stop(); }); }

async function ensureLocalStream() {
	var fp = localMediaFingerprint(), c = localMediaConstraints();
	if (!c.audio && !c.video) { stopStream(localStream); localStream = null; localMediaKey = fp; updateVideoElements(); return null; }
	if (localStream && localMediaKey === fp) return localStream;
	stopStream(localStream);
	localStream = await navigator.mediaDevices.getUserMedia(c);
	localMediaKey = fp;
	updateVideoElements();
	return localStream;
}

function candidateToJson(c) {
	if (!c) return null;
	if (typeof c.toJSON === "function") return c.toJSON();
	return { candidate: c.candidate, sdpMid: c.sdpMid, sdpMLineIndex: c.sdpMLineIndex, usernameFragment: c.usernameFragment };
}

async function flushPendingCandidates() {
	var q = pendingCandidates.slice(); pendingCandidates = [];
	while (q.length > 0) {
		try { await pc.addIceCandidate(new RTCIceCandidate(q.shift())); } catch (e) { logEvent("Failed to add queued ICE: " + e.message); }
	}
}

async function addRemoteCandidate(c) {
	if (!c || !c.candidate) return;
	if (!pc || !pc.remoteDescription) { pendingCandidates.push(c); return; }
	try { await pc.addIceCandidate(new RTCIceCandidate(c)); } catch (e) { logEvent("Failed to add ICE: " + e.message); }
}

function createPeerConnection() {
	if (pc) { pc.close(); pc = null; }
	remoteStream = new MediaStream();
	updateVideoElements();
	pc = new RTCPeerConnection(iceServers ? { iceServers: iceServers } : undefined);
	setPeerConnectionState(pc.connectionState || "new");

	pc.onicecandidate = function (e) {
		if (e.candidate && n21Handle && currentPeer) {
			var msg = { request: "trickle", candidate: candidateToJson(e.candidate) };
			/* always send trickle to current peer */
			msg.username = currentPeer;
			n21Handle.send({ message: msg });
			setLastSignal("trickle");
		}
	};
	pc.ontrack = function (e) {
		e.streams[0].getTracks().forEach(function (t) { remoteStream.addTrack(t); });
		updateVideoElements();
		logEvent("Received remote " + e.track.kind + " track");
	};
	pc.onconnectionstatechange = function () {
		var s = pc ? (pc.connectionState || "unknown") : "closed";
		setPeerConnectionState(s);
		if (s === "connected") setCallState("incall");
		if (s === "failed") logEvent("PeerConnection failed");
	};
	pc.oniceconnectionstatechange = function () { logEvent("ICE state: " + pc.iceConnectionState); };
	return pc;
}

async function preparePeerConnection() {
	createPeerConnection();
	var s = await ensureLocalStream();
	if (s) s.getTracks().forEach(function (t) { pc.addTrack(t, s); });
	return pc;
}

/* ---------- UI state ---------- */
function clearIncomingCall() {
	incomingCaller = null; incomingOffer = null; incomingPosition = null;
	$("#incoming-caller").text("unknown");
	$("#incoming-position").text("-");
	$("#incoming-call-panel").addClass("hide");
}

function resetCallState() {
	clearIncomingCall();
	setCurrentPeer(null);
	setCallState("idle");
	setPeerConnectionState("new");
	selectedQueueUsername = null;
	updateQueueButtons();
}

function closePeerConnection() {
	if (pc) {
		pc.onicecandidate = null; pc.ontrack = null;
		pc.onconnectionstatechange = null; pc.oniceconnectionstatechange = null;
		pc.close(); pc = null;
	}
	remoteStream = null; pendingCandidates = []; updateVideoElements();
}

function cleanupAfterHangup() {
	closePeerConnection();
	stopStream(localStream); localStream = null; localMediaKey = null;
	updateVideoElements(); resetCallState(); refreshUsers();
}

function updateButtons() {
	var reg = !!myUsername;
	$("#register").prop("disabled", !n21Handle || !!myUsername);
	$("#unregister").prop("disabled", !n21Handle || !myUsername);
	$("#refresh-users").prop("disabled", !reg);

	/* Caller controls */
	var selectedUser = lastUsers.find(function (u) { return u.username === ($("#user-list .table-active").data("username") || ""; });
	var canCall = reg && selectedUser && selectedUser.username !== myUsername && callState === "idle" && selectedUser.status === "idle";
	$("#call-btn").prop("disabled", !canCall);
	$("#hangup-btn").prop("disabled", callState === "idle");

	/* Callee controls */
	updateQueueButtons();
}

function updateQueueButtons() {
	var hasQueue = queueEntries && queueEntries.length > 0;
	var hasSelection = !!selectedQueueUsername;
	$("#accept-queue-btn").prop("disabled", !hasSelection || callState === "incall");
	$("#reject-queue-btn").prop("disabled", !hasSelection);
	$("#hangup-btn-callee").prop("disabled", callState !== "incall");
}

/* ---------- render user list ---------- */
function statusBadge(st) {
	if (st === "idle")    return '<span class="badge bg-success">idle</span>';
	if (st === "calling")  return '<span class="badge bg-primary">calling</span>';
	if (st === "ringing")  return '<span class="badge bg-warning text-dark">ringing</span>';
	if (st === "incall")   return '<span class="badge bg-info">incall</span>';
	return '<span class="badge bg-secondary">' + st + '</span>';
}

function renderUserList(users) {
	var body = $("#user-list"); lastUsers = users || [];
	$("#user-count").text(lastUsers.length);
	body.empty();
	if (lastUsers.length === 0) { body.append('<tr><td colspan="3" class="text-muted">No registered users</td></tr>'); updateButtons(); return; }
	lastUsers.forEach(function (u) {
		var isSelf = u.username === myUsername;
		var tr = $('<tr class="user-row"></tr>');
		tr.attr("data-username", u.username);
		if (u.username === ($("#user-list .table-active").data("username") || "")) tr.addClass("table-active");
		tr.append("<td>" + u.username + (isSelf ? ' <span class="badge bg-light text-dark">you</span>' : "") + "</td>");
		tr.append("<td>" + statusBadge(u.status) + "</td>");
		if (!isSelf) {
			tr.on("click", function () {
				$("#user-list .table-active").removeClass("table-active");
				tr.addClass("table-active");
				updateButtons();
			});
		}
		tr.append("<td></td>");
		body.append(tr);
	});
	updateButtons();
}

/* ---------- render queue (callee side) ---------- */
function renderQueue() {
	var body = $("#queue-list");
	queueEntries = queueEntries || [];
	$("#queue-count").text(queueEntries.length);
	body.empty();
	if (queueEntries.length === 0) {
		body.append('<tr><td colspan="4" class="text-muted">Queue is empty</td></tr>');
		updateQueueButtons(); return;
	}
	queueEntries.forEach(function (e, i) {
		var tr = $('<tr class="queue-row"></tr>');
		if (e.username === selectedQueueUsername) tr.addClass("table-active");
		tr.append("<td>" + (i + 1) + "</td>");
		tr.append("<td>" + e.username + "</td>");
		tr.append("<td>" + (e.waiting || "-") + "s</td>");
		tr.on("click", function () {
			$("#queue-list .table-active").removeClass("table-active");
			tr.addClass("table-active");
			selectedQueueUsername = e.username;
			updateQueueButtons();
		});
		tr.append("<td></td>");
		body.append(tr);
	});
	updateQueueButtons();
}

/* ---------- plugin comms ---------- */
function sendPlugin(msg, jsep) {
	if (!n21Handle) return;
	var p = { message: msg };
	if (jsep) p.jsep = jsep;
	n21Handle.send(p);
}

function refreshUsers() { if (myUsername && n21Handle) sendPlugin({ request: "list" }); }

function startRefreshLoop() {
	if (refreshTimer) clearInterval(refreshTimer);
	refreshTimer = setInterval(refreshUsers, 5000);
}

/* ---------- call logic ---------- */
async function makeOffer() {
	await preparePeerConnection();
	var offer = await pc.createOffer({ offerToReceiveAudio: getMode() !== "sendonly", offerToReceiveVideo: getMode() !== "sendonly" });
	await pc.setLocalDescription(offer);
	return pc.localDescription;
}

function getSelectedUsername() {
	var tr = $("#user-list .table-active");
	return tr.length > 0 ? tr.data("username") : null;
}

async function placeCall() {
	var callee = getSelectedUsername();
	if (!callee || callee === myUsername) return;
	try {
		setCurrentPeer(callee);
		setCallState("calling");
		logEvent("Calling " + callee + ", waiting in queue...");
		var offer = await makeOffer();
		sendPlugin({ request: "call", username: callee }, offer);
		setLastSignal("call");
	} catch (e) { logEvent("Call setup failed: " + e.message); cleanupAfterHangup(); setCallState("error"); }
}

async function answerIncomingCall(callerUsername, jsep) {
	if (!jsep || !callerUsername) return;
	try {
		setCurrentPeer(callerUsername);
		await preparePeerConnection();
		await pc.setRemoteDescription(new RTCSessionDescription(jsep));
		await flushPendingCandidates();
		var answer = await pc.createAnswer();
		await pc.setLocalDescription(answer);
		sendPlugin({ request: "accept", username: callerUsername }, pc.localDescription);
		setLastSignal("accept");
		logEvent("Accepted call from " + callerUsername);
		clearIncomingCall();
		setCallState("connecting");
	} catch (e) { logEvent("Accept failed: " + e.message); sendPlugin({ request: "hangup", reason: "Failed to answer", username: callerUsername }); cleanupAfterHangup(); }
}

function rejectIncomingCall(callerUsername) {
	if (!callerUsername) return;
	logEvent("Rejected call from " + callerUsername);
	sendPlugin({ request: "hangup", reason: "Declined", username: callerUsername });
	clearIncomingCall(); resetCallState(); refreshUsers();
}

function hangupCall() {
	if (callState !== "idle") {
		sendPlugin({ request: "hangup", reason: "Explicit hangup" });
		logEvent("Sent hangup");
	}
	cleanupAfterHangup();
}

/* callee: accept from queue */
async function acceptFromQueue() {
	if (!selectedQueueUsername) return;
	/* the jsep will arrive via incomingcall event; but if we already have an incoming call from this user, use that */
	if (incomingCaller === selectedQueueUsername && incomingOffer) {
		await answerIncomingCall(incomingCaller, incomingOffer);
		return;
	}
	/* otherwise send accept and wait for incomingcall event with jsep */
	sendPlugin({ request: "accept", username: selectedQueueUsername });
	setLastSignal("accept");
	setCurrentPeer(selectedQueueUsername);
	setCallState("connecting");
	logEvent("Accepting " + selectedQueueUsername + " from queue");
}

function rejectFromQueue() {
	if (!selectedQueueUsername) return;
	sendPlugin({ request: "hangup", reason: "Declined", username: selectedQueueUsername });
	logEvent("Rejected " + selectedQueueUsername + " from queue");
	selectedQueueUsername = null;
	refreshUsers();
}

/* ---------- plugin event handler ---------- */
function handlePluginEvent(result, jsep) {
	var ev = result && result.event;
	if (!ev) return;
	setLastSignal(ev);

	if (ev === "registered") {
		myUsername = result.username;
		$("#registered-user").text(myUsername);
		$("#username").prop("disabled", true);
		setCallState("idle");
		/* decide role based on user list later; just log */
		logEvent("Registered as " + myUsername);
		startRefreshLoop(); refreshUsers();
	} else if (ev === "unregistered") {
		myUsername = null;
		$("#registered-user").text("not registered");
		$("#username").prop("disabled", false);
		setCallState("idle");
		queueEntries = []; renderQueue();
		logEvent("Unregistered");
	} else if (ev === "list") {
		renderUserList(result.list || []);
	} else if (ev === "calling") {
		/* caller side: now in queue */
		myPosition = result.position || null;
		myQueueLength = result.queue_length || null;
		$("#my-position").text(myPosition !== null ? myPosition : "-");
		$("#queue-length").text(myQueueLength !== null ? myQueueLength : "-");
		setCallState("calling");
		logEvent("In queue, position: " + myPosition + "/" + myQueueLength);
	} else if (ev === "queued") {
		/* caller side: queue position update */
		myPosition = result.position || null;
		myQueueLength = result.queue_length || null;
		$("#my-position").text(myPosition !== null ? myPosition : "-");
		$("#queue-length").text(myQueueLength !== null ? myQueueLength : "-");
		logEvent("Queue update: position " + myPosition + "/" + myQueueLength);
	} else if (ev === "queue") {
		/* callee side: full queue update */
		queueEntries = result.callers || [];
		renderQueue();
		logEvent("Queue updated, length: " + (result.queue_length || 0));
	} else if (ev === "incomingcall") {
		/* callee side: a caller is reaching me (may already be in queue) */
		incomingCaller = result.username;
		incomingPosition = result.position || null;
		incomingOffer = jsep;
		$("#incoming-caller").text(incomingCaller);
		$("#incoming-position").text(incomingPosition || "-");
		$("#incoming-call-panel").removeClass("hide");
		setCallState("incoming");
		logEvent("Incoming call from " + incomingCaller + " (pos " + incomingPosition + ")");
	} else if (ev === "accepted") {
		/* caller side: callee accepted me */
		setCurrentPeer(result.username || currentPeer);
		logEvent("Call accepted by " + (result.username || "peer"));
		setCallState("incall");
		if (jsep) {
			pc.setRemoteDescription(new RTCSessionDescription(jsep)).then(flushPendingCandidates).catch(function (e) { logEvent("Failed to apply answer: " + e.message); });
		}
		/* stop showing my queue position */
		myPosition = null; myQueueLength = null;
		$("#my-position").text("-"); $("#queue-length").text("-");
	} else if (ev === "trickle") {
		if (result.candidate) addRemoteCandidate(result.candidate);
		if (result.candidates && Array.isArray(result.candidates)) result.candidates.forEach(addRemoteCandidate);
	} else if (ev === "hangup") {
		logEvent("Call ended: " + (result.reason || "") + (result.username ? " (peer: " + result.username + ")" : ""));
		cleanupAfterHangup();
		/* also refresh queue if I am callee */
		if (myUsername) sendPlugin({ request: "list" });
	} else if (ev === "update") {
		logEvent("Renegotiation from " + (result.username || "peer"));
		if (jsep) handleRenegotiation(jsep);
	}
	updateButtons();
}

async function handleRenegotiation(jsep) {
	try {
		if (jsep.type === "answer") {
			if (!pc) return;
			await pc.setRemoteDescription(new RTCSessionDescription(jsep));
		} else if (jsep.type === "offer") {
			await preparePeerConnection();
			await pc.setRemoteDescription(new RTCSessionDescription(jsep));
			await flushPendingCandidates();
			var answer = await pc.createAnswer();
			await pc.setLocalDescription(answer);
			sendPlugin({ request: "set" }, pc.localDescription);
		}
	} catch (e) { logEvent("Renegotiation failed: " + e.message); }
}

function handlePluginMessage(msg) {
	if (msg.error) {
		logEvent("Error [" + (msg.error_code || "n/a") + "]: " + msg.error);
		if (callState !== "idle") cleanupAfterHangup();
		return;
	}
	if (msg.result) handlePluginEvent(msg.result, msg.jsep);
}

/* ---------- attach ---------- */
function attachPlugin() {
	Janus.debug("Attaching to janus.plugin.n21_videocall");
	n21Handle = null;
	janus.attach({
		plugin: "janus.plugin.n21_videocall",
		opaqueId: opaqueId,
		success: function (handle) {
			n21Handle = handle;
			$("#details").remove();
			$("#app").removeClass("hide");
			$("#server-value").text(Array.isArray(server) ? server.join(", ") : server);
			$("#start").removeAttr("disabled").text("Stop").off("click").on("click", function () { $(this).attr("disabled", true); janus.destroy(); });
			logEvent("Attached to " + handle.getPlugin() + " (" + handle.getId() + ")");
			updateButtons();
		},
		error: function (err) { logEvent("Attach failed: " + err); alert("Attach failed: " + err); },
		onmessage: function (msg, jsep) { Janus.debug("n21 msg", msg, jsep); handlePluginMessage(msg, jsep); },
		oncleanup: function () { logEvent("Plugin cleanup"); }
	});
}

function startJanus() {
	janus = new Janus({
		server: server, iceServers: iceServers,
		success: attachPlugin,
		error: function (err) { logEvent("Janus init failed: " + err); alert("Janus init failed: " + err); },
		destroyed: function () { window.location.reload(); }
	});
}

/* ---------- DOM ready ---------- */
$(document).ready(function () {
	setCallState("idle"); setPeerConnectionState("new"); setLastSignal("none");
	$("#server-value").text(Array.isArray(server) ? server.join(", ") : server);

	$("#register").on("click", function () {
		var u = normalizeUsername($("#username").val());
		if (!u) { alert("Enter a username"); return; }
		sendPlugin({ request: "register", username: u });
		logEvent("Registering as " + u);
	});
	$("#unregister").on("click", function () {
		sendPlugin({ request: "unregister" });
		logEvent("Unregistering");
	});
	$("#refresh-users").on("click", refreshUsers);
	$("#call-btn").on("click", placeCall);
	$("#hangup-btn").on("click", hangupCall);
	$("#hangup-btn-callee").on("click", hangupCall);
	$("#accept-incoming-btn").on("click", function () { if (incomingCaller && incomingOffer) answerIncomingCall(incomingCaller, incomingOffer); });
	$("#reject-incoming-btn").on("click", function () { if (incomingCaller) rejectIncomingCall(incomingCaller); });
	$("#accept-queue-btn").on("click", acceptFromQueue);
	$("#reject-queue-btn").on("click", rejectFromQueue);
	$("#call-mode, #enable-audio, #enable-video").on("change", updateButtons);

	$("#start").one("click", function () {
		$(this).attr("disabled", true).off("click");
		if (!Janus.isWebrtcSupported()) { alert("No WebRTC support"); return; }
		Janus.init({ debug: true, callback: startJanus });
	});

	window.addEventListener("beforeunload", function () {
		if (n21Handle && callState !== "idle") n21Handle.send({ message: { request: "hangup", reason: "Peer left" } });
		if (refreshTimer) clearInterval(refreshTimer);
		stopStream(localStream); closePeerConnection();
	});
});
