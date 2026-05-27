/* global Janus, $, adapter */
/* global janus, iceServers, server, opaqueId */

var janus = null;
var fanoutHandle = null;
var opaqueId = "12nfanout-" + Janus.randomString(12);

var myUsername = null;
var currentPeer = null;
var incomingCaller = null;
var incomingOffer = null;
var callState = "idle";
var refreshTimer = null;

var pc = null;
var localStream = null;
var remoteStream = null;
var pendingCandidates = [];
var localMediaKey = null;
var lastUsers = [];

/* helpers */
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
	if (st === "calling") cls = "bg-primary";
	else if (st === "ringing" || st === "incoming") cls = "bg-warning text-dark";
	else if (st === "connecting") cls = "bg-info";
	else if (st === "incall") cls = "bg-success";
	else if (st === "error") cls = "bg-danger";
	setBadgeText("#call-state", st, cls);
	updateButtons();
}

function setPeerConnectionState(st) {
	var cls = "bg-secondary";
	if (st === "connecting") cls = "bg-info";
	else if (st === "connected") cls = "bg-success";
	else if (st === "failed" || st === "closed") cls = "bg-danger";
	setBadgeText("#pc-state", st, cls);
}

function setCurrentPeer(p) { currentPeer = p || null; $("#current-peer").text(currentPeer || "none"); }
function setLastSignal(v) { $("#last-signal").text(v || "none"); }

function normalizeUsername(v) { return (v || "").trim(); }

/* multi-select for 1-to-N */
var selectedPeers = [];

function setSelectedPeers(peers) {
	selectedPeers = peers || [];
	renderUserList(lastUsers);
	updateButtons();
}

function getMode() { return $("#call-mode").val(); }
function wantsAudio() { return $("#enable-audio").is(":checked"); }
function wantsVideo() { return $("#enable-video").is(":checked"); }
function canSendMedia() { return getMode() !== "recvonly" && (wantsAudio() || wantsVideo()); }
function localMediaConstraints() {
	if (getMode() === "recvonly") return { audio: false, video: false };
	return { audio: wantsAudio(), video: wantsVideo() };
}
function localMediaFingerprint() { return JSON.stringify(localMediaConstraints()); }

/* video / PC helpers (same pattern as p2p demo) */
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
		if (e.candidate && fanoutHandle && currentPeer) {
			fanoutHandle.send({ message: { request: "trickle", candidate: candidateToJson(e.candidate), username: currentPeer } });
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

function clearIncomingCall() {
	incomingCaller = null; incomingOffer = null;
	$("#incoming-caller").text("unknown");
	$("#incoming-targets").text("");
	$("#incoming-call-panel").addClass("hide");
}

function resetCallState() { clearIncomingCall(); setCurrentPeer(null); setCallState("idle"); setPeerConnectionState("new"); }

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
	$("#register").prop("disabled", !fanoutHandle || !!myUsername);
	$("#unregister").prop("disabled", !fanoutHandle || !myUsername);
	$("#refresh-users").prop("disabled", !reg);
	var canCall = reg && selectedPeers.length > 0 && callState === "idle";
	$("#call-btn").prop("disabled", !canCall);
	$("#hangup-btn").prop("disabled", callState === "idle");
	$("#accept-btn").prop("disabled", !(callState === "incoming" && incomingOffer));
	$("#reject-btn").prop("disabled", !(callState === "incoming"));
}

/* user list: now with checkboxes for multi-select */
function statusBadge(st) {
	if (st === "idle") return '<span class="badge bg-success">idle</span>';
	if (st === "calling" || st === "ringing") return '<span class="badge bg-warning text-dark">' + st + '</span>';
	if (st === "incall") return '<span class="badge bg-primary">incall</span>';
	return '<span class="badge bg-secondary">' + st + '</span>';
}

function renderUserList(users) {
	var body = $("#user-list");
	lastUsers = users || [];
	$("#user-count").text(lastUsers.length);
	body.empty();
	if (lastUsers.length === 0) { body.append('<tr><td colspan="3" class="text-muted">No registered users</td></tr>'); updateButtons(); return; }
	lastUsers.forEach(function (u) {
		var isSelf = u.username === myUsername;
		var checked = selectedPeers.indexOf(u.username) >= 0;
		var tr = $('<tr class="user-row"></tr>');
		tr.append('<td>' + u.username + (isSelf ? ' <span class="badge bg-light text-dark">you</span>' : '') + '</td>');
		tr.append('<td>' + statusBadge(u.status) + '</td>');
		if (!isSelf) {
			tr.append('<td><input type="checkbox" class="form-check-input user-check" data-username="' + u.username + '" ' + (checked ? 'checked' : '') + '></td>');
		} else {
			tr.append('<td></td>');
		}
		body.append(tr);
	});
	$(".user-check").on("change", function () {
		var uname = $(this).data("username");
		if (this.checked) { if (selectedPeers.indexOf(uname) < 0) selectedPeers.push(uname); }
		else { selectedPeers = selectedPeers.filter(function (x) { return x !== uname; }); }
		updateButtons();
	});
	updateButtons();
}

/* plugin comms */
function sendPlugin(msg, jsep) {
	if (!fanoutHandle) return;
	var p = { message: msg };
	if (jsep) p.jsep = jsep;
	fanoutHandle.send(p);
}

function refreshUsers() { if (myUsername && fanoutHandle) sendPlugin({ request: "list" }); }

function startRefreshLoop() {
	if (refreshTimer) clearInterval(refreshTimer);
	refreshTimer = setInterval(refreshUsers, 5000);
}

/* call logic */
async function makeOffer() {
	await preparePeerConnection();
	var offer = await pc.createOffer({ offerToReceiveAudio: getMode() !== "sendonly", offerToReceiveVideo: getMode() !== "sendonly" });
	await pc.setLocalDescription(offer);
	return pc.localDescription;
}

async function placeCall() {
	if (selectedPeers.length === 0) return;
	try {
		setCallState("calling");
		logEvent("Creating fanout offer to: " + selectedPeers.join(", "));
		var offer = await makeOffer();
		/* send one "call" with "usernames" array */
		sendPlugin({ request: "call", usernames: selectedPeers }, offer);
		setLastSignal("call");
	} catch (e) { logEvent("Call setup failed: " + e.message); cleanupAfterHangup(); setCallState("error"); }
}

async function answerIncomingCall() {
	if (!incomingOffer || !incomingCaller) return;
	try {
		setCurrentPeer(incomingCaller);
		await preparePeerConnection();
		await pc.setRemoteDescription(new RTCSessionDescription(incomingOffer));
		await flushPendingCandidates();
		var answer = await pc.createAnswer();
		await pc.setLocalDescription(answer);
		sendPlugin({ request: "accept", username: incomingCaller }, pc.localDescription);
		setLastSignal("accept");
		logEvent("Accepted call from " + incomingCaller);
		clearIncomingCall();
		setCallState("connecting");
	} catch (e) { logEvent("Accept failed: " + e.message); sendPlugin({ request: "hangup", reason: "Failed to answer" }); cleanupAfterHangup(); }
}

function rejectIncomingCall() {
	if (!incomingCaller) return;
	logEvent("Rejected call from " + incomingCaller);
	sendPlugin({ request: "hangup", reason: "Declined", username: incomingCaller });
	clearIncomingCall(); resetCallState(); refreshUsers();
}

function hangupCall() {
	if (callState !== "idle") {
		sendPlugin({ request: "hangup", reason: "Explicit hangup" });
		logEvent("Sent hangup");
	}
	cleanupAfterHangup();
}

/* event handler */
function handlePluginEvent(result, jsep) {
	var ev = result && result.event;
	if (!ev) return;
	setLastSignal(ev);
	if (ev === "registered") {
		myUsername = result.username;
		$("#registered-user").text(myUsername);
		$("#username").prop("disabled", true);
		setCallState("idle");
		logEvent("Registered as " + myUsername);
		startRefreshLoop(); refreshUsers();
	} else if (ev === "unregistered") {
		myUsername = null;
		$("#registered-user").text("not registered");
		$("#username").prop("disabled", false);
		setCallState("idle");
		logEvent("Unregistered");
	} else if (ev === "list") {
		renderUserList(result.list || []);
	} else if (ev === "calling") {
		/* caller side: fanout sent */
		logEvent("Fanout call placed, targets: " + (result.targets ? result.targets.join(", ") : ""));
		setCallState("calling");
	} else if (ev === "incomingcall") {
		/* callee side */
		incomingCaller = result.username;
		$("#incoming-caller").text(incomingCaller);
		$("#incoming-targets").text((result.targets || []).join(", "));
		$("#incoming-call-panel").removeClass("hide");
		setCallState("incoming");
		incomingOffer = jsep;
		logEvent("Incoming fanout call from " + incomingCaller);
	} else if (ev === "accepted") {
		setCurrentPeer(result.username || currentPeer);
		logEvent("Call accepted by " + (result.username || "peer"));
		setCallState("incall");
		if (jsep) {
			pc.setRemoteDescription(new RTCSessionDescription(jsep)).then(flushPendingCandidates).catch(function (e) { logEvent("Failed to apply answer: " + e.message); });
		}
	} else if (ev === "cancelled") {
		/* callee side: another callee answered first */
		logEvent("Call cancelled: " + (result.reason || "") + (result.username ? " (caller: " + result.username + ")" : ""));
		clearIncomingCall(); resetCallState(); refreshUsers();
	} else if (ev === "trickle") {
		if (result.candidate) addRemoteCandidate(result.candidate);
		if (result.candidates && Array.isArray(result.candidates)) result.candidates.forEach(addRemoteCandidate);
	} else if (ev === "hangup") {
		logEvent("Call ended: " + (result.reason || "") + (result.username ? " (peer: " + result.username + ")" : ""));
		cleanupAfterHangup();
	}
	updateButtons();
}

function handlePluginMessage(msg) {
	if (msg.error) { logEvent("Error [" + (msg.error_code || "n/a") + "]: " + msg.error); if (callState !== "idle") cleanupAfterHangup(); return; }
	if (msg.result) handlePluginEvent(msg.result, msg.jsep);
}

/* attach */
function attachPlugin() {
	janus.attach({
		plugin: "janus.plugin.12n_videocall",
		opaqueId: opaqueId,
		success: function (handle) {
			fanoutHandle = handle;
			$("#details").remove();
			$("#app").removeClass("hide");
			$("#server-value").text(Array.isArray(server) ? server.join(", ") : server);
			$("#start").removeAttr("disabled").text("Stop").off("click").on("click", function () { $(this).attr("disabled", true); janus.destroy(); });
			logEvent("Attached to " + handle.getPlugin() + " (" + handle.getId() + ")");
			updateButtons();
		},
		error: function (err) { logEvent("Attach failed: " + err); alert("Attach failed: " + err); },
		onmessage: function (msg, jsep) { Janus.debug("12n msg", msg, jsep); handlePluginMessage(msg, jsep); },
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
	$("#accept-btn").on("click", answerIncomingCall);
	$("#reject-btn").on("click", rejectIncomingCall);
	$("#call-mode, #enable-audio, #enable-video").on("change", updateButtons);

	$("#start").one("click", function () {
		$(this).attr("disabled", true).off("click");
		if (!Janus.isWebrtcSupported()) { alert("No WebRTC support"); return; }
		Janus.init({ debug: true, callback: startJanus });
	});

	window.addEventListener("beforeunload", function () {
		if (fanoutHandle && callState !== "idle") fanoutHandle.send({ message: { request: "hangup", reason: "Peer left" } });
		if (refreshTimer) clearInterval(refreshTimer);
		stopStream(localStream); closePeerConnection();
	});
});
