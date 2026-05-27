/* global Janus:readonly, server:readonly, iceServers:readonly */

var janus = null;
var p2pHandle = null;
var opaqueId = "p2pvideocall-" + Janus.randomString(12);

var myUsername = null;
var selectedPeer = null;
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

function logEvent(message) {
	var timestamp = new Date().toLocaleTimeString();
	var current = $("#event-log").text();
	var next = "[" + timestamp + "] " + message + "\n";
	$("#event-log").text(current + next);
	var panel = $("#event-log").get(0);
	panel.scrollTop = panel.scrollHeight;
}

function setBadgeText(selector, value, cssClass) {
	$(selector)
		.removeClass("bg-secondary bg-primary bg-success bg-info bg-warning bg-danger text-dark")
		.addClass(cssClass || "bg-secondary")
		.text(value);
}

function setCallState(state) {
	callState = state;
	var cssClass = "bg-secondary";
	if(state === "calling") {
		cssClass = "bg-primary";
	} else if(state === "ringing" || state === "incoming") {
		cssClass = "bg-warning text-dark";
	} else if(state === "connecting") {
		cssClass = "bg-info";
	} else if(state === "incall") {
		cssClass = "bg-success";
	} else if(state === "error") {
		cssClass = "bg-danger";
	}
	setBadgeText("#call-state", state, cssClass);
	updateButtons();
}

function setPeerConnectionState(state) {
	var cssClass = "bg-secondary";
	if(state === "connecting") {
		cssClass = "bg-info";
	} else if(state === "connected") {
		cssClass = "bg-success";
	} else if(state === "failed" || state === "closed") {
		cssClass = "bg-danger";
	}
	setBadgeText("#pc-state", state, cssClass);
}

function setSelectedPeer(peer) {
	selectedPeer = peer || null;
	$("#selected-peer").text(selectedPeer || "none");
	renderUserList(lastUsers);
	updateButtons();
}

function setCurrentPeer(peer) {
	currentPeer = peer || null;
	$("#current-peer").text(currentPeer || "none");
}

function setLastSignal(value) {
	$("#last-signal").text(value || "none");
}

function normalizeUsername(value) {
	return (value || "").trim();
}

function getMode() {
	return $("#call-mode").val();
}

function wantsAudio() {
	return $("#enable-audio").is(":checked");
}

function wantsVideo() {
	return $("#enable-video").is(":checked");
}

function canSendMedia() {
	return getMode() !== "recvonly" && (wantsAudio() || wantsVideo());
}

function localMediaConstraints() {
	if(getMode() === "recvonly") {
		return { audio: false, video: false };
	}
	return {
		audio: wantsAudio(),
		video: wantsVideo()
	};
}

function localMediaFingerprint() {
	var constraints = localMediaConstraints();
	return JSON.stringify(constraints);
}

function updateVideoElements() {
	var localVideo = $("#localvideo").get(0);
	var remoteVideo = $("#remotevideo").get(0);
	if(localStream && localStream.getTracks().length > 0) {
		localVideo.srcObject = localStream;
		$("#local-placeholder").addClass("hide");
		$("#localvideo").removeClass("hide");
	} else {
		localVideo.srcObject = null;
		$("#localvideo").addClass("hide");
		$("#local-placeholder").removeClass("hide");
	}
	if(remoteStream && remoteStream.getTracks().length > 0) {
		remoteVideo.srcObject = remoteStream;
		$("#remote-placeholder").addClass("hide");
		$("#remotevideo").removeClass("hide");
	} else {
		remoteVideo.srcObject = null;
		$("#remotevideo").addClass("hide");
		$("#remote-placeholder").removeClass("hide");
	}
}

function stopStream(stream) {
	if(!stream) {
		return;
	}
	stream.getTracks().forEach(function(track) {
		track.stop();
	});
}

async function ensureLocalStream() {
	var fingerprint = localMediaFingerprint();
	var constraints = localMediaConstraints();
	if(!constraints.audio && !constraints.video) {
		stopStream(localStream);
		localStream = null;
		localMediaKey = fingerprint;
		updateVideoElements();
		return null;
	}
	if(localStream && localMediaKey === fingerprint) {
		return localStream;
	}
	stopStream(localStream);
	localStream = await navigator.mediaDevices.getUserMedia(constraints);
	localMediaKey = fingerprint;
	updateVideoElements();
	return localStream;
}

function candidateToJson(candidate) {
	if(!candidate) {
		return null;
	}
	if(typeof candidate.toJSON === "function") {
		return candidate.toJSON();
	}
	return {
		candidate: candidate.candidate,
		sdpMid: candidate.sdpMid,
		sdpMLineIndex: candidate.sdpMLineIndex,
		usernameFragment: candidate.usernameFragment
	};
}

async function flushPendingCandidates() {
	var queued = pendingCandidates.slice();
	pendingCandidates = [];
	while(queued.length > 0) {
		try {
			await pc.addIceCandidate(new RTCIceCandidate(queued.shift()));
		} catch (error) {
			logEvent("Failed to add queued ICE candidate: " + error.message);
		}
	}
}

async function addRemoteCandidate(candidate) {
	if(!candidate || !candidate.candidate) {
		return;
	}
	if(!pc || !pc.remoteDescription) {
		pendingCandidates.push(candidate);
		return;
	}
	try {
		await pc.addIceCandidate(new RTCIceCandidate(candidate));
	} catch (error) {
		logEvent("Failed to add remote ICE candidate: " + error.message);
	}
}

function createPeerConnection() {
	if(pc) {
		pc.close();
		pc = null;
	}
	remoteStream = new MediaStream();
	updateVideoElements();
	pc = new RTCPeerConnection(iceServers ? { iceServers: iceServers } : undefined);
	setPeerConnectionState(pc.connectionState || "new");
	pc.onicecandidate = function(event) {
		if(event.candidate && p2pHandle && currentPeer) {
			p2pHandle.send({
				message: {
					request: "trickle",
					candidate: candidateToJson(event.candidate)
				}
			});
			setLastSignal("trickle");
		}
	};
	pc.ontrack = function(event) {
		event.streams[0].getTracks().forEach(function(track) {
			remoteStream.addTrack(track);
		});
		updateVideoElements();
		logEvent("Received remote " + event.track.kind + " track");
	};
	pc.onconnectionstatechange = function() {
		var state = pc ? (pc.connectionState || "unknown") : "closed";
		setPeerConnectionState(state);
		if(state === "connected") {
			setCallState("incall");
		}
		if(state === "failed") {
			logEvent("PeerConnection failed");
		}
	};
	pc.oniceconnectionstatechange = function() {
		logEvent("ICE connection state: " + pc.iceConnectionState);
	};
	return pc;
}

async function preparePeerConnection() {
	var stream = null;
	createPeerConnection();
	stream = await ensureLocalStream();
	if(stream) {
		stream.getTracks().forEach(function(track) {
			pc.addTrack(track, stream);
		});
	}
	return pc;
}

function clearIncomingCall() {
	incomingCaller = null;
	incomingOffer = null;
	$("#incoming-caller").text("unknown");
	$("#incoming-call-panel").addClass("hide");
}

function resetCallState() {
	clearIncomingCall();
	setCurrentPeer(null);
	setCallState("idle");
	setPeerConnectionState("new");
}

function closePeerConnection() {
	if(pc) {
		pc.onicecandidate = null;
		pc.ontrack = null;
		pc.onconnectionstatechange = null;
		pc.oniceconnectionstatechange = null;
		pc.close();
		pc = null;
	}
	remoteStream = null;
	pendingCandidates = [];
	updateVideoElements();
}

function cleanupAfterHangup(keepLocalMedia) {
	closePeerConnection();
	if(!keepLocalMedia) {
		stopStream(localStream);
		localStream = null;
		localMediaKey = null;
	}
	updateVideoElements();
	resetCallState();
	refreshUsers();
}

function updateButtons() {
	var registered = !!myUsername;
	var selectedUserEntry = lastUsers.find(function(item) {
		return item.username === selectedPeer;
	});
	var selectedIsIdle = !!selectedUserEntry && selectedUserEntry.status === "idle";
	var canCall = registered &&
		!!selectedPeer &&
		selectedPeer !== myUsername &&
		(callState === "idle") &&
		selectedIsIdle;
	$("#register").prop("disabled", !p2pHandle || !!myUsername);
	$("#refresh-users").prop("disabled", !registered);
	$("#call-btn").prop("disabled", !canCall);
	$("#hangup-btn").prop("disabled", !(callState !== "idle"));
	$("#accept-btn").prop("disabled", !(callState === "incoming" && incomingOffer));
	$("#reject-btn").prop("disabled", !(callState === "incoming"));
}

function statusBadge(status) {
	if(status === "idle") {
		return '<span class="badge bg-success">idle</span>';
	}
	if(status === "calling" || status === "ringing") {
		return '<span class="badge bg-warning text-dark">' + status + '</span>';
	}
	if(status === "incall") {
		return '<span class="badge bg-primary">incall</span>';
	}
	return '<span class="badge bg-secondary">' + status + '</span>';
}

function renderUserList(users) {
	var body = $("#user-list");
	lastUsers = users || [];
	$("#user-count").text(lastUsers.length);
	body.empty();
	if(lastUsers.length === 0) {
		body.append('<tr><td colspan="2" class="text-muted">No registered users</td></tr>');
		updateButtons();
		return;
	}
	lastUsers.forEach(function(user) {
		var isSelf = user.username === myUsername;
		var row = $('<tr class="user-row"></tr>');
		row.attr("data-username", user.username);
		if(user.username === selectedPeer) {
			row.addClass("table-active");
		}
		row.append('<td>' + user.username + (isSelf ? ' <span class="badge bg-light text-dark">you</span>' : '') + '</td>');
		row.append("<td>" + statusBadge(user.status) + "</td>");
		if(!isSelf) {
			row.on("click", function() {
				setSelectedPeer(user.username);
			});
		}
		body.append(row);
	});
	updateButtons();
}

function sendPlugin(message, jsep) {
	if(!p2pHandle) {
		return;
	}
	var payload = { message: message };
	if(jsep) {
		payload.jsep = jsep;
	}
	p2pHandle.send(payload);
}

function refreshUsers() {
	if(!p2pHandle || !myUsername) {
		return;
	}
	sendPlugin({ request: "list" });
}

function startRefreshLoop() {
	if(refreshTimer) {
		clearInterval(refreshTimer);
	}
	refreshTimer = setInterval(refreshUsers, 5000);
}

async function makeOffer() {
	var mode = getMode();
	await preparePeerConnection();
	if(mode !== "recvonly" && !canSendMedia()) {
		throw new Error("Enable audio or video, or switch to receive-only mode");
	}
	var offer = await pc.createOffer({
		offerToReceiveAudio: mode !== "sendonly",
		offerToReceiveVideo: mode !== "sendonly"
	});
	await pc.setLocalDescription(offer);
	return pc.localDescription;
}

async function placeCall() {
	if(!selectedPeer || selectedPeer === myUsername) {
		return;
	}
	try {
		setCurrentPeer(selectedPeer);
		setCallState("calling");
		logEvent("Creating local offer for " + selectedPeer);
		var localOffer = await makeOffer();
		sendPlugin({ request: "call", username: selectedPeer }, localOffer);
		setLastSignal("call");
	} catch (error) {
		logEvent("Call setup failed: " + error.message);
		cleanupAfterHangup(false);
		setCallState("error");
	}
}

async function answerIncomingCall() {
	if(!incomingOffer || !incomingCaller) {
		return;
	}
	try {
		setCurrentPeer(incomingCaller);
		await preparePeerConnection();
		await pc.setRemoteDescription(new RTCSessionDescription(incomingOffer));
		await flushPendingCandidates();
		var answer = await pc.createAnswer();
		await pc.setLocalDescription(answer);
		sendPlugin({ request: "accept" }, pc.localDescription);
		setLastSignal("accept");
		logEvent("Accepted call from " + incomingCaller);
		clearIncomingCall();
		setCallState("connecting");
	} catch (error) {
		logEvent("Failed to accept incoming call: " + error.message);
		sendPlugin({ request: "hangup", reason: "Failed to create answer" });
		cleanupAfterHangup(false);
	}
}

function rejectIncomingCall() {
	if(!incomingCaller) {
		return;
	}
	logEvent("Rejected incoming call from " + incomingCaller);
	sendPlugin({ request: "hangup", reason: "Declined" });
	clearIncomingCall();
	resetCallState();
	refreshUsers();
}

function hangupCurrentCall(reason) {
	var hangupReason = reason || "Explicit hangup";
	if(callState !== "idle") {
		sendPlugin({ request: "hangup", reason: hangupReason });
		logEvent("Sent hangup: " + hangupReason);
	}
	cleanupAfterHangup(false);
}

async function handleRenegotiation(jsep) {
	if(!jsep) {
		return;
	}
	try {
		if(jsep.type === "answer") {
			if(!pc) {
				logEvent("Ignoring remote answer because no PeerConnection exists");
				return;
			}
			await pc.setRemoteDescription(new RTCSessionDescription(jsep));
			await flushPendingCandidates();
			logEvent("Applied remote answer");
			return;
		}
		if(!pc) {
			await preparePeerConnection();
		}
		await pc.setRemoteDescription(new RTCSessionDescription(jsep));
		await flushPendingCandidates();
		var answer = await pc.createAnswer();
		await pc.setLocalDescription(answer);
		sendPlugin({ request: "set" }, pc.localDescription);
		setLastSignal("set-answer");
		logEvent("Processed remote offer update");
	} catch (error) {
		logEvent("Renegotiation failed: " + error.message);
	}
}

function handlePluginEvent(result, jsep) {
	var event = result && result.event;
	if(!event) {
		return;
	}
	setLastSignal(event);
	if(event === "registered") {
		myUsername = result.username;
		$("#registered-user").text(myUsername);
		$("#username").prop("disabled", true);
		setCallState("idle");
		logEvent("Registered as " + myUsername);
		startRefreshLoop();
		refreshUsers();
	} else if(event === "unregistered") {
		myUsername = null;
		$("#registered-user").text("not registered");
		$("#username").prop("disabled", false);
		if(refreshTimer) { clearInterval(refreshTimer); refreshTimer = null; }
		setCallState("idle");
		logEvent("Unregistered");
	} else if(event === "list") {
		renderUserList(result.list || []);
	} else if(event === "calling") {
		logEvent("Call request accepted by server, waiting for peer " + result.username);
		setCurrentPeer(result.username || currentPeer);
		setCallState("calling");
	} else if(event === "ringing") {
		logEvent("Peer " + result.username + " is ringing");
		setCurrentPeer(result.username || currentPeer);
		setCallState("ringing");
	} else if(event === "incomingcall") {
		incomingCaller = result.username;
		incomingOffer = jsep;
		$("#incoming-caller").text(incomingCaller || "unknown");
		$("#incoming-call-panel").removeClass("hide");
		setCurrentPeer(incomingCaller);
		setCallState("incoming");
		logEvent("Incoming call from " + incomingCaller);
	} else if(event === "accepted") {
		setCurrentPeer(result.username || currentPeer);
		setCallState("incall");
		logEvent("Call accepted by " + (result.username || "peer"));
		if(jsep) {
			if(!pc) {
				logEvent("Received remote answer but there is no active PeerConnection");
				return;
			}
			pc.setRemoteDescription(new RTCSessionDescription(jsep))
				.then(flushPendingCandidates)
				.catch(function(error) {
					logEvent("Failed to apply remote answer: " + error.message);
				});
		}
	} else if(event === "update") {
		logEvent("Received renegotiation update from " + (result.username || "peer"));
		handleRenegotiation(jsep);
	} else if(event === "trickle") {
		if(result.candidate) {
			addRemoteCandidate(result.candidate);
		}
		if(result.candidates && Array.isArray(result.candidates)) {
			result.candidates.forEach(addRemoteCandidate);
		}
	} else if(event === "set") {
		logEvent("Local renegotiation message sent");
	} else if(event === "hangup") {
		logEvent("Call ended by " + (result.username || "peer") + " (" + (result.reason || "no reason") + ")");
		cleanupAfterHangup(false);
	}
	updateButtons();
}

function handlePluginMessage(msg, jsep) {
	var result = msg.result;
	if(msg.error) {
		logEvent("Plugin error [" + (msg.error_code || "n/a") + "]: " + msg.error);
		if(callState !== "idle") {
			cleanupAfterHangup(false);
		}
		return;
	}
	if(result) {
		handlePluginEvent(result, jsep);
	}
}

function attachPlugin() {
	janus.attach({
		plugin: "janus.plugin.p2p_videocall",
		opaqueId: opaqueId,
		success: function(pluginHandle) {
			p2pHandle = pluginHandle;
			$("#details").remove();
			$("#app").removeClass("hide");
			$("#server-value").text(Array.isArray(server) ? server.join(", ") : server);
			$("#start").removeAttr("disabled").text("Stop").off("click").on("click", function() {
				$(this).attr("disabled", true);
				janus.destroy();
			});
			logEvent("Attached to " + p2pHandle.getPlugin() + " (" + p2pHandle.getId() + ")");
			updateButtons();
		},
		error: function(error) {
			logEvent("Failed to attach plugin: " + error);
			alert("Failed to attach plugin: " + error);
		},
		onmessage: function(msg, jsep) {
			Janus.debug("P2P plugin message", msg, jsep);
			handlePluginMessage(msg, jsep);
		},
		oncleanup: function() {
			logEvent("Plugin cleanup notification received");
		}
	});
}

function startJanus() {
	janus = new Janus({
		server: server,
		iceServers: iceServers,
		success: attachPlugin,
		error: function(error) {
			logEvent("Janus session creation failed: " + error);
			alert("Janus session creation failed: " + error);
		},
		destroyed: function() {
			window.location.reload();
		}
	});
}

$(document).ready(function() {
	setCallState("idle");
	setPeerConnectionState("new");
	setLastSignal("none");
	$("#server-value").text(Array.isArray(server) ? server.join(", ") : server);
	$("#register").on("click", function() {
		var username = normalizeUsername($("#username").val());
		if(!username) {
			alert("Please choose a username first");
			return;
		}
		sendPlugin({ request: "register", username: username });
		logEvent("Registering as " + username);
	});
	$("#refresh-users").on("click", refreshUsers);
	$("#unregister").on("click", function() {
		sendPlugin({ request: "unregister" });
		logEvent("Unregistering");
	});
	$("#call-btn").on("click", placeCall);
	$("#hangup-btn").on("click", function() {
		hangupCurrentCall("Explicit hangup");
	});
	$("#accept-btn").on("click", answerIncomingCall);
	$("#reject-btn").on("click", rejectIncomingCall);
	$("#call-mode, #enable-audio, #enable-video").on("change", function() {
		updateButtons();
	});
	$("#start").one("click", function() {
		$(this).attr("disabled", true).off("click");
		if(!Janus.isWebrtcSupported()) {
			alert("No WebRTC support...");
			return;
		}
		Janus.init({
			debug: true,
			callback: startJanus
		});
	});
	window.addEventListener("beforeunload", function() {
		if(p2pHandle && callState !== "idle") {
			sendPlugin({ request: "hangup", reason: "Peer left page" });
		}
		if(refreshTimer) {
			clearInterval(refreshTimer);
		}
		stopStream(localStream);
		closePeerConnection();
	});
});
