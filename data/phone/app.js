// Phone page for "Camera colour" in PTZ Controls (see docs/phone-api.md).
// It mirrors the same calibration as the dock on the OBS computer: the
// computer sends the state with every text already translated, the phone
// shows it and sends button presses back. No frameworks, no external files.
"use strict";

(function () {
	const $ = (id) => document.getElementById(id);

	// Used only until /api/texts answers (or if it can't be reached).
	let T = {
		title: "Camera colour",
		disconnected: "Disconnected — reconnecting…",
		pinTitle: "Type the number shown on the computer",
		pinButton: "Connect",
		pinHelp: "Or scan the code on the computer again.",
		cancel: "Cancel",
		confirmTitle: "Are you sure?",
		preview: "Camera picture",
		cornersOnPc: "Place the corners on the computer.",
		stopped: "The phone page was turned off on the computer.",
	};
	// Look of known buttons when the computer doesn't say which is primary.
	const STYLE = {
		start: "primary",
		apply: "good",
		save_shot: "primary",
		fix_colour: "primary",
		check_again: "primary",
		continue_colour: "primary",
		undo_all: "quiet",
		back: "quiet",
		cancel: "quiet",
		leave_camera: "quiet",
	};
	const ROW = { apply: "card", skip: "card" }; // share one row
	const PREVIEW_PAGES = { hold: 1, corners: 1 };
	const PREVIEW_MIN_MS = 500; // at most ~2 pictures a second
	const POLL_TIMEOUT_MS = 35000; // the computer answers within ~25 s
	const RETRY_MS = 2500;
	const STOPPED_AFTER_MS = 30000;

	let state = null;
	let connected = false;
	let offlineSince = 0;
	let pollGen = 0;
	let pollCtl = null; // AbortController of the running long poll
	let busyAction = "";
	let localError = "";
	let asking = null; // { action, extra, answers }

	const show = (el, on) => el.classList.toggle("hidden", !on);
	const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
	const s_ = (v) => (v === null || v === undefined ? "" : String(v));
	const setText = (id, v) => {
		const t = s_(v);
		$(id).textContent = t;
		return t;
	};
	const setBox = (id, v) => show($(id), !!setText(id, v));

	// ------------------------------------------------------------ network

	async function request(path, opts, timeoutMs, onCtl) {
		const ctl = typeof AbortController === "function" ? new AbortController() : null;
		if (onCtl) onCtl(ctl);
		const t = ctl ? setTimeout(() => ctl.abort(), timeoutMs || 15000) : 0;
		try {
			const init = Object.assign({ credentials: "same-origin", cache: "no-store" }, opts || {});
			if (ctl) init.signal = ctl.signal;
			const r = await fetch(path, init);
			let body = null;
			try {
				body = await r.json();
			} catch (e) {
				body = null;
			}
			return { status: r.status, ok: r.ok, body: body || {} };
		} finally {
			if (t) clearTimeout(t);
		}
	}

	function post(path, data, timeoutMs) {
		const init = { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify(data || {}) };
		return request(path, init, timeoutMs);
	}

	async function loadTexts() {
		try {
			const r = await request("/api/texts", {}, 8000);
			if (r.ok && r.body.text) T = Object.assign({}, T, r.body.text);
		} catch (e) {
			// keep the built-in texts
		}
		document.title = T.title;
		$("appTitle").textContent = T.title;
		$("loadingText").textContent = T.title;
	}

	// ------------------------------------------------------------ pairing

	// The QR code is normally swapped for a cookie by the computer before this
	// page loads. If a code is still in the address, try it, then remove it.
	function codeFromAddress() {
		const q = new URLSearchParams(location.search);
		return q.get("pair") || "";
	}

	function showPair(message) {
		pollGen++;
		state = null;
		closeAsk();
		show($("loading"), false);
		show($("app"), false);
		show($("conn"), false);
		show($("pair"), true);
		setText("pairTitle", T.pinTitle);
		setText("pairBtn", T.pinButton);
		setText("pairHelp", T.pinHelp);
		setText("pairErr", message);
		$("dot").className = "";
	}

	async function pair(data) {
		const r = await post("/api/pair", data, 10000);
		return r.ok ? "" : s_(r.body.message) || "…";
	}

	$("pin").addEventListener("input", () => {
		$("pin").value = $("pin").value.replace(/\D/g, "").slice(0, 6);
	});
	$("pin").addEventListener("keydown", (e) => {
		if (e.key === "Enter") $("pairBtn").click();
	});
	$("pairBtn").addEventListener("click", async () => {
		const pin = $("pin").value;
		if (pin.length !== 6) {
			$("pin").focus();
			return;
		}
		$("pairBtn").disabled = true;
		setText("pairErr", "");
		try {
			const err = await pair({ pin: pin });
			if (err) {
				setText("pairErr", err);
			} else {
				$("pin").value = "";
				show($("pair"), false);
				show($("loading"), true);
				startPolling();
			}
		} catch (e) {
			setText("pairErr", T.disconnected);
		} finally {
			$("pairBtn").disabled = false;
		}
	});

	// ------------------------------------------------------------ state

	function setConnected(on) {
		if (on) offlineSince = 0;
		else if (!offlineSince) offlineSince = Date.now();
		if (on === connected) return updateConn();
		connected = on;
		updateConn();
		renderButtons();
	}

	function updateConn() {
		$("dot").className = connected ? "ok" : offlineSince ? "bad" : "";
		const away = !connected && !!offlineSince;
		const long = away && Date.now() - offlineSince > STOPPED_AFTER_MS;
		$("connText").textContent = long ? T.stopped + "\n" + T.disconnected : T.disconnected;
		show($("conn"), away && !!state);
		if (away && !state) $("loadingText").textContent = $("connText").textContent;
		document.body.classList.toggle("offline", away);
	}

	async function pollLoop(gen) {
		while (gen === pollGen) {
			let r = null;
			try {
				const since = state ? "?since=" + encodeURIComponent(state.rev) : "";
				r = await request("/api/state" + since, {}, POLL_TIMEOUT_MS, (c) => (pollCtl = c));
			} catch (e) {
				r = null; // network gone, or the phone page was turned off
			}
			if (gen !== pollGen) return;
			if (r && r.status === 401) {
				showPair("");
				return;
			}
			if (r && r.ok && r.body.rev !== undefined) {
				setConnected(true);
				applyState(r.body);
				continue;
			}
			if (r && r.status === 503) {
				setConnected(true); // OBS is busy for a moment
				await sleep(1000);
				continue;
			}
			setConnected(false);
			await sleep(RETRY_MS);
		}
	}

	function startPolling() {
		pollGen++;
		// Drop the old request at once instead of leaving it waiting.
		if (pollCtl) pollCtl.abort();
		pollCtl = null;
		pollLoop(pollGen);
	}

	// What the operator sees, without the picture counter (a new camera
	// picture alone bumps rev about twice a second on the hold page).
	const sameStep = (a, b) => {
		if (!a || !b) return false;
		const strip = (x) => JSON.stringify(Object.assign({}, x, { rev: 0, previewRev: 0, preview: false }));
		return strip(a) === strip(b);
	};

	function applyState(s) {
		const prev = state;
		state = s;
		if (!sameStep(prev, s)) localError = "";
		// A question about a step that is gone (answered or moved on at the
		// computer) must not stay on the phone.
		if (asking && prev && prev.page !== s.page) closeAsk();
		render();
	}

	// ------------------------------------------------------------ actions

	async function act(action, extra) {
		if (!connected || busyAction) return;
		busyAction = action;
		localError = "";
		renderButtons();
		let r = null;
		try {
			r = await post("/api/action", Object.assign({ action: action }, extra || {}), 20000);
		} catch (e) {
			r = null;
		}
		busyAction = "";
		if (!r) {
			setConnected(false);
			return;
		}
		if (r.status === 401) {
			showPair(s_(r.body.message));
			return;
		}
		if (!r.ok && r.body.error === "confirm" && r.body.confirm) {
			openAsk(action, extra || {}, r.body.confirm);
		} else if (!r.ok && r.body.error !== "not_now") {
			localError = s_(r.body.message);
		}
		render(); // the long poll brings the new state
	}

	// A question from the computer: one button per choice plus Cancel. On a
	// choice, send the same action again with all answers so far.
	function openAsk(action, extra, q) {
		const answers = Object.assign({}, extra.confirm || {});
		asking = { action: action, extra: extra, answers: answers };
		const box = $("ask");
		box.classList.toggle("onair", /onair/.test(s_(q.id)));
		setText("askTitle", q.title || T.confirmTitle);
		setText("askText", q.text);
		setText("askCancel", q.cancel || T.cancel);
		const choices = $("askChoices");
		choices.textContent = "";
		for (const c of q.choices || []) {
			const b = document.createElement("button");
			b.type = "button";
			b.className = "btn " + (c.primary ? (/onair/.test(s_(q.id)) ? "danger" : "primary") : "secondary");
			b.textContent = s_(c.label);
			b.addEventListener("click", () => {
				const a = asking;
				if (!a) return;
				a.answers[q.id] = c.value;
				closeAsk();
				act(a.action, Object.assign({}, a.extra, { confirm: a.answers }));
			});
			choices.appendChild(b);
		}
		show(box, true);
		$("askCancel").focus(); // the safe choice has focus
		if (navigator.vibrate) navigator.vibrate(150);
	}

	function closeAsk() {
		asking = null;
		show($("ask"), false);
	}

	$("askCancel").addEventListener("click", closeAsk);
	document.addEventListener("keydown", (e) => {
		if (e.key === "Escape" && asking) closeAsk();
	});

	// ------------------------------------------------------------ render

	function render() {
		const s = state;
		if (!s) return;
		show($("pair"), false);
		show($("loading"), false);
		show($("app"), true);

		show($("onair"), !!s.onAir);
		setBox("live", s.live);
		setText("title", s.title || [s.camera, s.shot].filter(Boolean).join(" – "));
		setText("heading", s.heading);
		const dup = s.page === "hold" && s.detectText && s.message === s.detectText;
		setText("message", dup ? "" : s.message);
		show($("busy"), !!s.busy);
		setBox("error", localError || s.error);
		setBox("hint", s.hint);
		setBox("notice", s.notice);

		const p = s.progress;
		show($("progress"), !!(p && p.total));
		if (p && p.total) $("progressFill").style.width = Math.min(1, p.step / p.total) * 100 + "%";

		renderPick(s);
		renderPreview(s);

		const g = setText("grade", s.grade);
		$("grade").className = "grade " + ({ excellent: "excellent", good: "good", needs_work: "needs" }[s.gradeKey] || "");
		setText("gradeText", s.gradeText);
		setText("summary", s.summary);
		show($("gradeCard"), !!(g || s.gradeText || s.summary));

		show($("tip"), !!(s.tip && s.tip.text));
		if (s.tip) {
			setText("tipCount", s.tip.count);
			setText("tipText", s.tip.text);
		}

		renderCard(s.card);
		setBox("outcome", s.outcome && s.outcome.text);
		$("outcome").className = "banner outcome " + s_(s.outcome && s.outcome.tone) + ($("outcome").textContent ? "" : " hidden");

		renderButtons();
		updateConn();
	}

	function renderCard(c) {
		show($("suggest"), !!c);
		if (!c) return;
		setText("cardText", c.text);
		setBox("cardChange", c.change);
		setBox("cardByHand", c.byHand);
		const ol = $("cardSteps");
		ol.textContent = "";
		for (const step of c.steps || []) {
			const li = document.createElement("li");
			li.textContent = s_(step);
			ol.appendChild(li);
		}
		show(ol, ol.children.length > 0);
	}

	function fillChoices(box, items, send) {
		box.textContent = "";
		for (const it of items) {
			const b = document.createElement("button");
			b.type = "button";
			b.className = "btn secondary pick";
			b.setAttribute("role", "radio");
			b.setAttribute("aria-checked", it.selected ? "true" : "false");
			b.textContent = s_(it.name);
			b.addEventListener("click", () => act("choose_camera", send(it)));
			box.appendChild(b);
		}
	}

	function renderPick(s) {
		const cams = s.page === "pick" && Array.isArray(s.cameras) ? s.cameras : [];
		const shots = s.page === "pick" && Array.isArray(s.shots) ? s.shots : [];
		fillChoices($("cameraList"), cams.length > 1 ? cams : [], (c) => ({ camera: c.name }));
		fillChoices($("shotList"), shots.length > 1 ? shots : [], (sh) => ({ shot: sh.id }));
		show($("pick"), cams.length > 1 || shots.length > 1);
	}

	// ------------------------------------------------------------ preview

	let wantedPreview = ""; // previewRev the page should show
	let shownPreview = "";
	let previewLoading = false;
	let previewTimer = 0;
	let lastPreviewAt = 0;

	function renderPreview(s) {
		const on = !!PREVIEW_PAGES[s.page] && (!!s.preview || s.page === "hold");
		show($("previewCard"), on);
		$("preview").alt = T.preview;
		show($("preview"), !!s.preview);
		const kind = { found: "found", hold_still: "still" }[s.detect] || "";
		const dt = on && s.detect !== "none" ? s_(s.detectText) : "";
		$("detect").textContent = dt;
		$("detect").className = "detect " + kind;
		const corners = s.page === "corners";
		setText("cornersOnPc", corners ? T.cornersOnPc : "");
		show($("cornersOnPc"), corners);
		if (!on || !s.preview) {
			wantedPreview = "";
			return;
		}
		wantedPreview = s_(s.previewRev);
		pumpPreview();
	}

	function pumpPreview() {
		if (previewLoading || previewTimer || !wantedPreview || wantedPreview === shownPreview || document.hidden) return;
		const wait = PREVIEW_MIN_MS - (Date.now() - lastPreviewAt);
		if (wait > 0) {
			previewTimer = setTimeout(() => {
				previewTimer = 0;
				pumpPreview();
			}, wait);
			return;
		}
		const want = wantedPreview;
		const img = new Image();
		previewLoading = true;
		lastPreviewAt = Date.now();
		const done = (ok) => {
			previewLoading = false;
			if (ok) {
				$("preview").src = img.src;
				shownPreview = want;
			} else {
				lastPreviewAt = Date.now() + 1000; // back off a little
			}
			pumpPreview();
		};
		img.onload = () => done(true);
		img.onerror = () => done(false);
		img.src = "/api/preview.jpg?r=" + encodeURIComponent(want);
	}

	// ------------------------------------------------------------ buttons

	function renderButtons() {
		const box = $("actions");
		box.textContent = "";
		const s = state;
		if (!s) return;
		const avail = s.buttons || {};
		const labels = s.labels || {};
		let row = null;
		let rowName = "";
		const names = Array.isArray(s.order) ? s.order.filter((n) => n in avail) : Object.keys(avail);
		for (const name of names) {
			const b = document.createElement("button");
			b.type = "button";
			let style = STYLE[name] || "secondary";
			if (s.primary) style = name === s.primary ? (name === "apply" ? "good" : "primary") : style === "quiet" ? "quiet" : "secondary";
			b.className = "btn " + style + (busyAction === name ? " busy" : "");
			b.textContent = s_(labels[name] || name);
			let enabled = !!avail[name];
			if (name === "apply" && s.card && s.card.canApply === false) enabled = false;
			b.disabled = !enabled || !connected || !!busyAction;
			b.addEventListener("click", () => act(name));
			const group = ROW[name] || "";
			if (group) {
				if (!row || rowName !== group) {
					row = document.createElement("div");
					row.className = "row";
					rowName = group;
					box.appendChild(row);
				}
				row.appendChild(b);
			} else {
				row = null;
				rowName = "";
				box.appendChild(b);
			}
		}
		for (const el of document.querySelectorAll(".btn.pick")) el.disabled = !connected || !!busyAction || !!s.busy;
		for (const el of document.querySelectorAll("#ask .btn")) el.disabled = !!busyAction;
	}

	// ------------------------------------------------------------ start

	document.addEventListener("visibilitychange", () => {
		if (document.hidden) return;
		pumpPreview();
		if (state) startPolling(); // fresh state at once when the phone wakes
	});
	window.addEventListener("online", () => {
		if (state) startPolling();
	});
	setInterval(() => {
		if (offlineSince) updateConn();
	}, 5000);

	async function boot() {
		await loadTexts();
		const code = codeFromAddress();
		if (code) {
			history.replaceState(null, "", "/");
			try {
				await pair({ code: code }); // a spent code is fine if already paired
			} catch (e) {
				// the state request below decides
			}
		}
		startPolling();
	}

	boot();
})();
