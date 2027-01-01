/*
 * venture.js - VENTURE web UI behaviour
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Everything here is presentation: theme, the AI panel, toasts, keyboard
 * shortcuts, small table conveniences. All data movement goes through hx-*
 * attributes rendered by the server, so this file never builds a URL or
 * knows a route -- the one exception is resuming the AI thread named in
 * localStorage, whose URL the server rendered in the first place.
 */

(function (window, document) {
	"use strict";

	var STORAGE_THEME = "venture.theme";
	var STORAGE_PANEL = "venture.ai.open";
	var STORAGE_THREAD = "venture.ai.thread";
	var STORAGE_WIDTH = "venture.ai.width";
	var STORAGE_DRAFT = "venture.ai.draft";
	var STORAGE_LAST = "venture.ai.last";

	/* A send in flight. One at a time: a second question before the
	 * first answer would interleave two replies into one log. */
	var chatBusy = false;
	var chatBusyTimer = null;
	var STORAGE_RECENT = "venture.palette.recent";

	/* The moment a "g" was pressed, for the two-key jumps. */
	var pendingGo = 0;

	/*
	 * What gets a scroll-entry animation: whole content blocks only.
	 *
	 * Deliberately not table rows. Staggering a hundred rows makes a list
	 * unreadable while it plays and, worse, makes it look empty to anyone
	 * scanning it -- which is what a list page is for. Board columns are
	 * in; the cards inside them are not, because a card can also arrive
	 * mid-drag.
	 */
	/*
	 * The assistant's mark, kept byte-identical to VENTURE_SPARK in
	 * venture-web-server.c. This is the optimistic echo of a message the
	 * server then re-renders; if the two disagree the avatar visibly
	 * changes the moment the real response arrives.
	 */
	var SPARK_SVG = "<svg viewBox=\"0 0 24 24\" fill=\"currentColor\" "
		+ "aria-hidden=\"true\" focusable=\"false\">"
		+ "<path d=\"M12 2.5l1.9 6.1 6.1 1.9-6.1 1.9-1.9 6.1-1.9-6.1"
		+ "L4 10.5l6.1-1.9L12 2.5z\"/></svg>";

	var REVEAL_SELECTOR = [
		".main > .card",
		".main > .grid > .card",
		".main > .grid > .stat",
		".main > .bento > *",
		".main > .dash-grid > .card",
		".main > .dash-grid > .dash-card",
		".main > .stat-row > .stat",
		".main > .board > .board-column"
	].join(",");

	/* ------------------------------------------------------------------ */
	/* Theme                                                               */
	/* ------------------------------------------------------------------ */

	/*
	 * Applying the stored theme before first paint is what prevents the
	 * white flash on a dark-theme reload. This function is also emitted
	 * inline in <head> by the server for exactly that reason; running it
	 * again here is harmless and keeps the logic in one place.
	 */
	function applyTheme(theme) {
		var root = document.documentElement;

		if (theme === "light" || theme === "dark" || theme === "mocha") {
			root.setAttribute("data-theme", theme);
		} else {
			/* "system" means: remove the override and let the
			 * prefers-color-scheme media query decide. */
			root.removeAttribute("data-theme");
		}

		document.querySelectorAll("[data-theme-option]").forEach(function (el) {
			el.classList.toggle("active",
				el.getAttribute("data-theme-option") === theme);
		});
	}

	/*
	 * The configured default (ui.theme) is what applies until the person
	 * picks one; the server hands it over in window.VENTURE_THEME_DEFAULT
	 * from the same inline script that applies it before first paint.
	 */
	function defaultTheme() {
		return window.VENTURE_THEME_DEFAULT || "system";
	}

	function storedTheme() {
		try {
			return window.localStorage.getItem(STORAGE_THEME) || defaultTheme();
		} catch (e) {
			return defaultTheme();
		}
	}

	function setTheme(theme) {
		try {
			window.localStorage.setItem(STORAGE_THEME, theme);
		} catch (e) {
			/* Private browsing with storage disabled: the theme still
			 * applies for this page, it just will not persist. */
		}

		applyTheme(theme);
	}

	function cycleTheme() {
		var order = ["system", "light", "dark", "mocha"];
		var next = order[(order.indexOf(storedTheme()) + 1) % order.length];

		setTheme(next);
		toast("Theme: " + next, "info");
	}

	/* ------------------------------------------------------------------ */
	/* Toasts                                                              */
	/* ------------------------------------------------------------------ */

	function toastContainer() {
		var container = document.querySelector(".toasts");

		if (!container) {
			container = document.createElement("div");
			container.className = "toasts";
			document.body.appendChild(container);
		}

		return container;
	}

	function toast(message, kind, timeout) {
		var el = document.createElement("div");

		el.className = "toast " + (kind || "");
		el.textContent = message;
		/* A failure interrupts; anything else waits its turn in the
		 * container's polite live region. */
		if ((kind || "").indexOf("negative") >= 0) {
			el.setAttribute("role", "alert");
		}
		toastContainer().appendChild(el);

		window.setTimeout(function () {
			el.style.opacity = "0";
			window.setTimeout(function () {
				if (el.parentNode) {
					el.parentNode.removeChild(el);
				}
			}, 200);
		}, timeout || 4000);

		return el;
	}

	/* ------------------------------------------------------------------ */
	/* Failures shown where they happened                                  */
	/* ------------------------------------------------------------------ */

	/*
	 * Every route reports a failure as JSON. A person should never be
	 * sent to it: an ordinary form is posted from here instead, so a
	 * refusal is shown above the form with everything typed still in it,
	 * and a success goes where the server sends it. htmx requests get the
	 * same message as a toast. With scripting off the server answers a
	 * browser with a page instead, so nobody sees JSON either way.
	 */
	function failureMessage(text) {
		try {
			var parsed = JSON.parse(text);

			if (parsed && parsed.message) {
				/* The service's name is for the log, not the reader. */
				var words = parsed.message.replace(/^Venture[A-Za-z]*: /, "");

				return words.charAt(0).toUpperCase() + words.slice(1);
			}
		} catch (ignored) {
			/* not JSON: a proxy's page, or nothing at all */
		}

		return "The result could not be confirmed. Check the record before trying again.";
	}

	function showFormError(form, message) {
		var box = form.querySelector("[data-form-error]");

		if (!box) {
			box = document.createElement("div");
			box.setAttribute("data-form-error", "");
			box.setAttribute("role", "alert");
			box.className = "form-error";
			form.insertBefore(box, form.firstChild);
		}

		box.textContent = "";
		var title = document.createElement("strong");
		title.textContent = "Please check this request. ";
		box.appendChild(title);
		box.appendChild(document.createTextNode(message));
		box.hidden = false;
		markInvalidField(form, message);
		box.scrollIntoView({ block: "center", behavior: "smooth" });
	}

	/*
	 * A refusal that starts with a field's wire name -- "assignee: ..." --
	 * marks that control, so the person sees which box to change. A label
	 * ("Part of: ...") names no control and marks nothing; the message
	 * above the form still says it. A picker's own button is marked too,
	 * since the select behind it is out of sight.
	 */
	function markInvalidField(form, message) {
		var named = /^([A-Za-z_][A-Za-z0-9_]*): /.exec(message || "");

		form.querySelectorAll("[aria-invalid]").forEach(function (el) {
			el.removeAttribute("aria-invalid");
		});

		if (!named) {
			return;
		}

		var control = form.querySelector("[name=\"" + named[1].toLowerCase() + "\"]");

		if (!control) {
			return;
		}

		control.setAttribute("aria-invalid", "true");

		var wrap = control.closest(".picker");
		var button = wrap ? wrap.querySelector(".picker-button") : null;

		if (button) {
			button.setAttribute("aria-invalid", "true");
		}
	}

	function postsInline(form) {
		if ((form.getAttribute("method") || "").toLowerCase() !== "post"
		    || form.hasAttribute("data-no-inline")
		    || form.getAttribute("target")
		    || (form.enctype || "").indexOf("multipart") === 0) {
			return false;
		}

		for (var i = 0; i < form.attributes.length; i++) {
			if (form.attributes[i].name.indexOf("hx-") === 0) {
				return false;
			}
		}

		return true;
	}

	function wireInlineForms() {
		document.addEventListener("submit", function (event) {
			var form = event.target;

			/* Anything that already handled its own submit keeps it. */
			if (event.defaultPrevented || !(form instanceof HTMLFormElement)
			    || !postsInline(form) || !window.fetch) {
				return;
			}

			event.preventDefault();
			if (form.ventureSubmitting) {
				return;
			}
			form.ventureSubmitting = true;

			var data = new FormData(form);
			var buttons = form.querySelectorAll("button[type=submit], button:not([type]), input[type=submit]");
			var disabled = Array.prototype.map.call(buttons, function (b) { return b.disabled; });

			function finish() {
				form.ventureSubmitting = false;
				buttons.forEach(function (b, i) { b.disabled = disabled[i]; });
			}

			if (event.submitter && event.submitter.name) {
				data.append(event.submitter.name, event.submitter.value);
			}

			buttons.forEach(function (b) { b.disabled = true; });

			/*
			 * same-origin: a redirect to another origin (a payment page, an
			 * identity provider) is refused before anything is sent there,
			 * rather than succeeding or failing on that site's CORS policy.
			 * The write already happened, so the operator is told to check
			 * the record -- never re-posted. A form whose answer goes to
			 * another origin carries data-no-inline and is posted by the
			 * browser. ("manual" would hide the Location of every
			 * same-origin post-redirect-get, which is most forms.)
			 */
			fetch(form.getAttribute("action") || window.location.href, {
				method: "POST",
				mode: "same-origin",
				body: new URLSearchParams(data),
				credentials: "same-origin",
				headers: { "Accept": "text/html", "X-Venture-Inline": "1" }
			}).then(function (response) {
				var type = response.headers.get("Content-Type") || "";

				if (!response.ok) {
					return response.text().then(function (text) {
						showFormError(form, failureMessage(text));
					});
				}

				/* A file -- an export, a PDF -- is saved, not shown. */
				if (type.indexOf("text/html") !== 0) {
					return response.blob().then(function (blob) {
						var link = document.createElement("a");
						var named = /filename="?([^";]+)"?/.exec(
							response.headers.get("Content-Disposition") || "");

						link.href = URL.createObjectURL(blob);
						link.download = named ? named[1] : "download";
						document.body.appendChild(link);
						link.click();
						link.remove();
					});
				}

				if (response.redirected) {
					window.location.assign(response.url);
					return null;
				}

				/* A page answered in place, as a plain post would. */
				return response.text().then(function (text) {
					document.open();
					document.write(text);
					document.close();
				});
			}).then(finish, function () {
				finish();
				/* The write may have committed before its reply was lost. */
				showFormError(form, "The result could not be confirmed. "
					+ "Check the record before trying again.");
			});
		});

		document.body.addEventListener("htmx:responseError", function (event) {
			var xhr = event.detail && event.detail.xhr;

			toast(failureMessage(xhr ? xhr.responseText : ""), "negative", 7000);
		});
	}

	/* ------------------------------------------------------------------ */
	/* The AI panel                                                        */
	/* ------------------------------------------------------------------ */

	function panel() {
		return document.querySelector(".ai-panel");
	}

	function setPanelOpen(open) {
		var el = panel();

		if (!el) {
			return;
		}

		el.classList.toggle("open", open);
		document.body.classList.toggle("ai-open", open);

		if (open) {
			document.querySelectorAll(".ai-fab.unread").forEach(function (fab) {
				fab.classList.remove("unread");
			});
		}

		try {
			window.localStorage.setItem(STORAGE_PANEL, open ? "1" : "0");
		} catch (e) {
			/* Not persisting the panel state is not worth failing over. */
		}

		if (open) {
			var input = el.querySelector(".chat-input textarea");

			if (input) {
				/* While the slide-in transition runs the panel is
				 * still visibility:hidden, and focusing a hidden
				 * element silently does nothing. Try now for the
				 * reduced-motion case, and again when the
				 * transition lands for everybody else. */
				input.focus();
				window.setTimeout(function () {
					if (el.classList.contains("open")) {
						input.focus();
					}
				}, 220);
			}

			scrollChatToBottom();
		}
	}

	function togglePanel() {
		var el = panel();

		setPanelOpen(el ? !el.classList.contains("open") : true);
	}

	function scrollChatToBottom() {
		var log = document.querySelector(".chat-log");

		if (log) {
			log.scrollTop = log.scrollHeight;
		}
	}

	function threadInput() {
		return document.getElementById("chat-thread");
	}

	function storedThread() {
		try {
			return window.localStorage.getItem(STORAGE_THREAD) || "";
		} catch (e) {
			return "";
		}
	}

	function rememberThread(id) {
		try {
			if (id) {
				window.localStorage.setItem(STORAGE_THREAD, id);
			} else {
				window.localStorage.removeItem(STORAGE_THREAD);
			}
		} catch (e) {
			/* The conversation still works; it just will not resume. */
		}
	}

	/*
	 * The server names the active thread by out-of-band-swapping the hidden
	 * #chat-thread input. Mirroring that value into localStorage after every
	 * swap is what lets the next page load -- or next week's session -- pick
	 * the conversation back up.
	 */
	function syncThreadFromInput() {
		var input = threadInput();

		if (input) {
			rememberThread(input.value);
		}
	}

	/*
	 * On page load, replay whichever conversation was active. The transcript
	 * request is an ordinary hx GET, so the response's OOB input also
	 * restores the hidden field and the panel title.
	 */
	function resumeThread() {
		var id = storedThread();
		var input = threadInput();

		if (!id || !input || !window.htmx) {
			return;
		}

		input.value = id;
		window.htmx.ajax("GET", "/ui/chat/thread/" + encodeURIComponent(id),
			"#chat-log");
	}

	/*
	 * The starter questions show while the conversation is empty and
	 * make way for it once it exists. Decided from the log itself rather
	 * than from state, so a replayed thread, a fresh one and a deleted
	 * one all get it right without each remembering to say so.
	 */
	function syncStarters() {
		var starters = document.getElementById("chat-starters");
		var log = document.getElementById("chat-log");

		if (!starters || !log) {
			return;
		}

		starters.hidden = !!log.querySelector(".msg, .thread-list");
	}

	function setChatBusy(busy) {
		var form = document.querySelector(".chat-input");
		var send = form && form.querySelector("button[type=submit]");

		chatBusy = busy;

		if (send) {
			send.disabled = busy;
		}

		window.clearTimeout(chatBusyTimer);

		if (busy) {
			/* A reply that never comes must not wedge the composer:
			 * the server's own timeout is well inside this. */
			chatBusyTimer = window.setTimeout(function () {
				setChatBusy(false);
				clearTyping();
			}, 180000);
		}
	}

	function currentPagePath() {
		return window.location.pathname || "/";
	}

	function isRecordPath(path) {
		return /^\/e\/[^/]+\/[1-9][0-9]*$/.test(path);
	}

	function rememberDraft(text) {
		try {
			if (text) {
				window.localStorage.setItem(STORAGE_DRAFT, text);
			} else {
				window.localStorage.removeItem(STORAGE_DRAFT);
			}
		} catch (e) {
			/* The draft lives in the box; it just will not survive
			 * a navigation. */
		}
	}

	function storedDraft() {
		try {
			return window.localStorage.getItem(STORAGE_DRAFT) || "";
		} catch (e) {
			return "";
		}
	}

	function rememberLastQuestion(text) {
		try {
			window.localStorage.setItem(STORAGE_LAST, text);
		} catch (e) {
			/* Then Up will recall nothing. */
		}
	}

	function lastQuestion() {
		try {
			return window.localStorage.getItem(STORAGE_LAST) || "";
		} catch (e) {
			return "";
		}
	}

	/* Puts a question in the composer and sends it, as if typed. */
	function askQuestion(text) {
		var textarea = document.querySelector(".chat-input textarea");
		var form = textarea && textarea.closest("form");

		if (!textarea || !form || !text) {
			return;
		}

		setPanelOpen(true);
		textarea.value = text;
		textarea.style.height = "auto";
		textarea.style.height = textarea.scrollHeight + "px";
		form.dispatchEvent(new Event("submit",
			{ bubbles: true, cancelable: true }));
	}

	/*
	 * Slash commands, for the hands that never leave the keyboard. Only
	 * a handful, and none of them talks to the model: a line starting
	 * with a slash that is not one of these is sent as a question.
	 *
	 * Returns true when the line was a command and has been handled.
	 */
	function runSlashCommand(line) {
		var word = line.trim().split(/\s+/)[0].toLowerCase();

		switch (word) {
		case "/new":
			startNewThread();
			return true;
		case "/threads":
		case "/history":
			if (window.htmx) {
				window.htmx.ajax("GET", "/ui/chat/threads", "#chat-log");
			}
			return true;
		case "/export":
			exportThread();
			return true;
		case "/close":
			setPanelOpen(false);
			return true;
		case "/help":
			toast("Type / for commands, @ to name a record, # for a "
				+ "knowledge base. Up recalls the last question; "
				+ "Shift+Enter is a new line.", "info", 8000);
			return true;
		default:
			return false;
		}
	}

	function exportThread() {
		var id = threadInput() && threadInput().value;

		if (!id) {
			toast("Nothing to export yet: start a conversation first",
			      "info");
			return;
		}

		window.location.href = "/ui/chat/thread/" + encodeURIComponent(id)
			+ "/export";
	}

	/*
	 * Rename from the resume list. A prompt rather than an inline
	 * editor: it is one line, it happens rarely, and the browser's own
	 * dialog needs no markup that could get out of step with the list.
	 */
	function renameThread(id, current) {
		var title = window.prompt("Name this conversation", current || "");

		if (title === null || title.trim() === "") {
			return;
		}

		var data = new URLSearchParams();

		data.set("title", title.trim());

		window.fetch("/ui/chat/thread/" + encodeURIComponent(id) + "/rename", {
			method: "POST",
			headers: { "Content-Type": "application/x-www-form-urlencoded" },
			body: data.toString(),
			credentials: "same-origin"
		}).then(function (response) {
			if (!response.ok) {
				throw new Error("rename failed (" + response.status + ")");
			}

			return response.json();
		}).then(function (body) {
			var row = document.querySelector(
				"[data-thread-item=\"" + body.id + "\"] .thread-title");
			var input = threadInput();
			var heading = document.getElementById("ai-panel-title");

			if (row) {
				row.textContent = body.title;
			}

			if (heading && input && String(input.value) === String(body.id)) {
				heading.textContent = body.title;
			}
		}).catch(function (failure) {
			toast("Could not rename: " + failure.message, "negative");
		});
	}

	/*
	 * A copy button on every reply, added after the fact so the server's
	 * render and the stored replay stay identical. Copies the text as
	 * displayed -- lists as lines, code as code -- not the markup.
	 */
	function wireReplyTools(root) {
		(root || document).querySelectorAll(".msg.ai .msg-content")
			.forEach(function (content) {
				if (content.ventureCopyWired
				    || content.closest(".typing-row")
				    || !content.textContent.trim()) {
					return;
				}

				content.ventureCopyWired = true;

				var button = document.createElement("button");

				button.type = "button";
				button.className = "msg-copy";
				button.title = "Copy this reply";
				button.textContent = "Copy";
				button.addEventListener("click", function () {
					var text = content.innerText.replace(/\n?Copy$/, "");

					if (navigator.clipboard && navigator.clipboard.writeText) {
						navigator.clipboard.writeText(text).then(function () {
							button.textContent = "Copied";
							window.setTimeout(function () {
								button.textContent = "Copy";
							}, 1500);
						}, function () {
							toast("Could not copy", "negative");
						});
					}
				});

				content.appendChild(button);
			});
	}

	function wireChatLogClicks() {
		var log = document.getElementById("chat-log");

		if (!log || log.ventureClicksWired) {
			return;
		}

		log.ventureClicksWired = true;

		/* One listener for the log: the rows are re-rendered on every
		 * swap and would lose per-row handlers. */
		log.addEventListener("click", function (event) {
			var retry = event.target.closest("[data-ai-retry]");
			var rename = event.target.closest("[data-ai-rename]");

			if (retry) {
				var last = lastQuestion();

				if (last) {
					retry.closest(".msg").remove();
					askQuestion(last);
				} else {
					toast("Nothing to retry", "info");
				}

				return;
			}

			if (rename) {
				var row = rename.closest("[data-thread-item]");
				var current = row && row.querySelector(".thread-title");

				renameThread(rename.getAttribute("data-ai-rename"),
				             current ? current.textContent : "");
			}
		});

		log.addEventListener("input", function (event) {
			var filter = event.target.closest("[data-ai-filter]");

			if (!filter) {
				return;
			}

			var needle = filter.value.trim().toLowerCase();

			log.querySelectorAll("[data-thread-item]").forEach(function (row) {
				row.hidden = needle !== ""
					&& row.textContent.toLowerCase().indexOf(needle) === -1;
			});
		});
	}

	function startNewThread() {
		var input = threadInput();
		var log = document.getElementById("chat-log");
		var title = document.getElementById("ai-panel-title");

		if (input) {
			input.value = "";
		}

		rememberThread("");

		if (log) {
			log.innerHTML = "";
		}

		syncStarters();

		if (title) {
			title.textContent = "Ask VENTURE";
		}

		var composer = document.querySelector(".chat-input textarea");

		if (composer) {
			composer.focus();
		}
	}

	/* ------------------------------------------------------------------ */
	/* Streaming replies                                                   */
	/* ------------------------------------------------------------------ */

	/*
	 * The server answers a streamed turn with an empty bubble naming the
	 * stream that will fill it. Opening that stream is this; what comes
	 * down it is prose, a line of status while the model is off calling
	 * a tool, and finally the whole reply rendered the way a stored one
	 * is -- markdown, links, approval cards -- which replaces everything
	 * the deltas painted.
	 *
	 * The deltas are put in with textContent, never innerHTML: they are
	 * the model's words arriving a fragment at a time, and a fragment
	 * cannot be escaped correctly on its own even if it were worth
	 * trying.
	 */
	function wireChatStream(root) {
		(root || document).querySelectorAll("[data-chat-stream]")
			.forEach(function (bubble) {
				if (bubble.ventureStreamBound || !window.EventSource) {
					return;
				}

				bubble.ventureStreamBound = true;
				openChatStream(bubble);
			});
	}

	function openChatStream(bubble) {
		var url = bubble.getAttribute("data-chat-stream");
		var text = bubble.querySelector("[data-chat-text]");
		var status = bubble.querySelector("[data-chat-status]");
		var source = new EventSource(url, { withCredentials: true });
		var finished = false;

		/*
		 * The finished reply, or the failure, in place of the bubble.
		 * Inserted before it and then the bubble removed, because the
		 * server sends several top-level nodes when the turn staged a
		 * change: the message, and a card per change to approve.
		 */
		function finish(html) {
			var holder = document.createElement("div");
			var parent = bubble.parentNode;

			finished = true;
			source.close();

			if (!parent) {
				setChatBusy(false);
				return;
			}

			holder.innerHTML = html;

			while (holder.firstChild) {
				parent.insertBefore(holder.firstChild, bubble);
			}

			parent.removeChild(bubble);

			/* The approval buttons are hx-post; nothing has wired
			 * them yet, because this markup never went through a
			 * swap. */
			if (window.htmx) {
				window.htmx.process(parent);
			}

			wireReplyTools(parent);
			setChatBusy(false);
			syncStarters();
			scrollChatToBottom();
			notifyIfPanelClosed();
		}

		source.addEventListener("delta", function (event) {
			if (status) {
				status.textContent = "";
			}

			if (text) {
				text.textContent += event.data;
			}

			scrollChatToBottom();
		});

		source.addEventListener("status", function (event) {
			if (status) {
				status.textContent = event.data.trim();
			}

			scrollChatToBottom();
		});

		source.addEventListener("done", function (event) {
			finish(event.data);
		});

		/*
		 * EventSource raises this both when a connection fails and
		 * when the server closes one, and it reconnects on its own
		 * unless told otherwise. The token is spent, so a reconnect
		 * would only ask for a turn that is no longer there --
		 * closing it here is what stops that becoming a loop.
		 */
		source.addEventListener("error", function () {
			if (finished) {
				return;
			}

			finished = true;
			source.close();

			if (status) {
				status.textContent = "";
			}

			var content = bubble.querySelector(".msg-content");
			var notice = document.createElement("div");
			var retry = document.createElement("div");
			var again = document.createElement("button");

			/* Built as nodes rather than markup. Half of this used to
			 * be an innerHTML string, which put the class name of a
			 * failure notice into the script inlined on every page --
			 * and a test looking for one on a dashboard found it. */
			notice.className = "notice negative";

			if (text && text.textContent !== "") {
				/* Half an answer is still worth keeping; what is
				 * missing is said underneath it. */
				notice.textContent = "The connection dropped before "
					+ "the answer finished.";
				content.appendChild(notice);
			} else {
				notice.textContent = "The assistant could not be reached.";
				content.textContent = "";
				content.appendChild(notice);
			}

			again.type = "button";
			again.className = "btn btn-sm";
			again.setAttribute("data-ai-retry", "");
			again.textContent = "Try again";
			retry.className = "chat-retry";
			retry.appendChild(again);
			content.appendChild(retry);
			bubble.classList.remove("streaming");

			setChatBusy(false);
			scrollChatToBottom();
		});
	}

	/* A reply that landed while the panel was closed is easy to miss. */
	function notifyIfPanelClosed() {
		if (!panel() || panel().classList.contains("open")) {
			return;
		}

		document.querySelectorAll(".ai-fab").forEach(function (fab) {
			fab.classList.add("unread");
		});
		toast("The assistant replied \u2014 Ctrl+/ to read it", "info", 6000);
	}

	/* ------------------------------------------------------------------ */
	/* The composer's menus: # for a knowledge base, / for a skill        */
	/* ------------------------------------------------------------------ */

	/*
	 * One popup for both. It watches the word at the caret: a word that
	 * starts with # offers the knowledge bases, and a / at the very
	 * start of the box offers the commands and the skills. What it
	 * offers comes from /ui/chat/complete, fetched once and kept for a
	 * minute, so opening the menu costs nothing after the first time.
	 * Arrow keys move, Enter or Tab picks, Escape closes; a click picks
	 * too. The commands are the ones the composer already understands,
	 * so the menu can only offer what typing could do.
	 */
	var completeState = null;
	var completeTimer = null;

	/*
	 * The commands the composer runs itself. They are listed here and
	 * not on the server because the script is what carries them out, and
	 * a menu offering one the script did not understand would be a menu
	 * that lies.
	 */
	var CLIENT_COMMANDS = [
		{ trigger: "new", name: "New conversation", description: "Start fresh" },
		{ trigger: "threads", name: "Conversations",
		  description: "Resume an earlier one" },
		{ trigger: "export", name: "Export",
		  description: "Download this conversation as org" },
		{ trigger: "close", name: "Close", description: "Hide the panel" },
		{ trigger: "help", name: "Help",
		  description: "What the composer understands" }
	];

	/*
	 * Where the token under the caret starts, by the same rule the
	 * harness applies: a slash only at the very start of the composer, an
	 * @ or a # at the start of a word, and no spaces inside.
	 *
	 * The server sends its own range back, in bytes. This is measured in
	 * the units the textarea actually slices by, which is the only way a
	 * question with an accent in it replaces the right characters.
	 */
	function completionRange(textarea) {
		var caret = textarea.selectionStart;
		var before = textarea.value.slice(0, caret);
		var slash = /^\/([^\s]*)$/.exec(before);
		var token = /(^|\s)([@#])([^\s]*)$/.exec(before);

		if (slash) {
			return { sigil: "/", start: 0, end: caret };
		}

		if (token) {
			return { sigil: token[2], start: caret - token[3].length - 1,
			         end: caret };
		}

		return null;
	}

	function completeMenu() {
		var menu = document.getElementById("chat-complete");

		if (!menu) {
			var form = document.querySelector(".chat-input");

			if (!form) {
				return null;
			}

			menu = document.createElement("div");
			menu.id = "chat-complete";
			menu.className = "chat-complete";
			menu.hidden = true;
			menu.setAttribute("role", "listbox");
			form.parentNode.insertBefore(menu, form);
		}

		return menu;
	}

	function closeCompletion() {
		var menu = document.getElementById("chat-complete");

		completeState = null;
		window.clearTimeout(completeTimer);

		if (menu) {
			menu.hidden = true;
			menu.innerHTML = "";
		}
	}

	function renderCompletion(textarea, range, kind, items) {
		var menu = completeMenu();

		if (!menu) {
			return;
		}

		/* The panel's own commands, filtered the way the server filtered
		 * its own: by what has been typed after the slash. */
		if (kind === "command") {
			var typed = textarea.value.slice(range.start + 1,
			                                range.end).toLowerCase();

			CLIENT_COMMANDS.forEach(function (command) {
				if (typed !== ""
				    && command.trigger.indexOf(typed) !== 0) {
					return;
				}

				items.push({ insert: "/" + command.trigger,
				             label: "/" + command.trigger,
				             name: command.name,
				             description: command.description,
				             origin: "panel", command: true });
			});

			items.push({ insert: "", label: "Harness\u2026", name: "",
			             description: "Every command, and where it came from",
			             origin: "", href: "/harness" });
		}

		if (items.length === 0) {
			closeCompletion();
			return;
		}

		completeState = { textarea: textarea, range: range, items: items,
		                  index: 0 };
		menu.innerHTML = "";

		items.forEach(function (item, i) {
			var row = document.createElement("div");
			var label = document.createElement("span");
			var name = document.createElement("span");
			var desc = document.createElement("span");
			var origin = document.createElement("span");

			row.className = "chat-complete-item" + (i === 0 ? " active" : "");
			row.setAttribute("role", "option");
			label.className = "chat-complete-label";
			label.textContent = item.label;
			name.className = "chat-complete-name";
			name.textContent = item.name || "";
			desc.className = "chat-complete-desc";
			desc.textContent = item.description || "";
			origin.className = "chat-complete-group";
			origin.textContent = item.origin || "";
			row.appendChild(label);
			row.appendChild(name);
			row.appendChild(desc);
			row.appendChild(origin);
			row.addEventListener("mousedown", function (event) {
				/* mousedown, so the composer keeps focus. */
				event.preventDefault();
				pickCompletion(i);
			});
			menu.appendChild(row);
		});

		menu.hidden = false;
	}

	function moveCompletion(delta) {
		var menu = document.getElementById("chat-complete");

		if (!completeState || !menu) {
			return;
		}

		var count = completeState.items.length;

		completeState.index = (completeState.index + delta + count) % count;

		menu.querySelectorAll(".chat-complete-item").forEach(function (row, i) {
			row.classList.toggle("active", i === completeState.index);

			if (i === completeState.index && row.scrollIntoView) {
				row.scrollIntoView({ block: "nearest" });
			}
		});
	}

	function pickCompletion(index) {
		if (!completeState) {
			return;
		}

		var state = completeState;
		var item = state.items[index === undefined ? state.index : index];
		var textarea = state.textarea;

		closeCompletion();

		if (!item) {
			return;
		}

		if (item.href) {
			window.location.href = item.href;
			return;
		}

		var value = textarea.value;

		textarea.value = value.slice(0, state.range.start) + item.insert
			+ value.slice(state.range.end);

		var caret = state.range.start + item.insert.length;

		textarea.setSelectionRange(caret, caret);
		textarea.style.height = "auto";
		textarea.style.height = textarea.scrollHeight + "px";
		rememberDraft(textarea.value);

		/*
		 * A command the panel runs goes at once. Everything else --
		 * a skill, a record, a base -- is part of a sentence that is
		 * not finished yet, and the menu reopens if the next thing
		 * typed is completable too.
		 */
		if (item.command) {
			runSlashCommand(item.insert);
			textarea.value = "";
			textarea.style.height = "auto";
			rememberDraft("");
			return;
		}

		updateCompletion(textarea);
	}

	/*
	 * What can be completed is the server's answer, not a guess here: it
	 * knows the commands on disk, the record types this person may read,
	 * and the knowledge bases. Debounced, because "@ticket/pay" is four
	 * searches if every keystroke asks.
	 */
	function updateCompletion(textarea) {
		var range = completionRange(textarea);

		if (!range) {
			closeCompletion();
			return;
		}

		window.clearTimeout(completeTimer);
		completeTimer = window.setTimeout(function () {
			var buffer = textarea.value;
			var cursor = textarea.selectionStart;
			var query = "?buffer=" + encodeURIComponent(buffer)
				+ "&cursor=" + encodeURIComponent(String(cursor));

			window.fetch("/ui/chat/complete" + query, {
				credentials: "same-origin"
			}).then(function (response) {
				return response.ok ? response.json() : null;
			}).then(function (body) {
				/* The caret may have moved on while this was in
				 * flight; what came back is about where it was. */
				var now = completionRange(textarea);

				if (!body || !now || now.sigil !== range.sigil
				    || textarea.value !== buffer) {
					return;
				}

				renderCompletion(textarea, now, body.kind,
				                 body.items || []);
			}).catch(function () {
				/* A menu is a convenience; losing it must not make
				 * the composer feel broken. */
			});
		}, 120);
	}

	/*
	 * The composer submits on Enter and inserts a newline on Shift+Enter,
	 * and grows with its content up to the CSS max-height. The form itself
	 * is an ordinary hx-post, so the send path is entirely server-driven.
	 */
	function wireComposer() {
		var textarea = document.querySelector(".chat-input textarea");

		if (!textarea || textarea.ventureWired) {
			return;
		}

		textarea.ventureWired = true;

		/* A half-typed question survives a click on a link. */
		if (textarea.value === "" && storedDraft()) {
			textarea.value = storedDraft();
		}

		textarea.addEventListener("input", function () {
			textarea.style.height = "auto";
			textarea.style.height = textarea.scrollHeight + "px";
			rememberDraft(textarea.value);
			updateCompletion(textarea);
		});

		textarea.addEventListener("blur", function () {
			/* After the click a menu row may be taking. */
			window.setTimeout(closeCompletion, 150);
		});

		/*
		 * On send: echo the question into the log immediately with a
		 * typing indicator after it, and clear the box. Waiting for the
		 * server to echo it back made every send feel dropped until the
		 * model finished -- the reply renders both sides, but the
		 * operator's half must not wait on the model's half.
		 *
		 * The hx runtime serialises the form synchronously inside the
		 * submit event, so the zero timeout runs after serialisation
		 * but before the reply.
		 */
		{
			var form = textarea.closest("form");

			if (form && !form.ventureClearWired) {
				form.ventureClearWired = true;

				/*
				 * Before the hx runtime sees the submit: a second
				 * send while one is in flight is dropped, and a
				 * slash command never leaves the browser. Capture
				 * phase, so this runs first whatever order the
				 * runtime wired itself in.
				 */
				form.addEventListener("submit", function (event) {
					var text = textarea.value.trim();

					if (text.charAt(0) === "/" && runSlashCommand(text)) {
						event.preventDefault();
						event.stopImmediatePropagation();
						textarea.value = "";
						textarea.style.height = "auto";
						rememberDraft("");
						return;
					}

					if (chatBusy) {
						event.preventDefault();
						event.stopImmediatePropagation();
						toast("Still answering the last one", "info", 2500);
						return;
					}

					if (text === "") {
						event.preventDefault();
						event.stopImmediatePropagation();
						return;
					}

					/* The page the question is about rides along;
					 * the server turns it into what the model sees. */
					var context = document.getElementById("chat-context");

					if (context) {
						context.value = currentPagePath();
					}

					/*
					 * And whether this browser can watch the answer
					 * being written. Asked for per send rather than
					 * once, so a form the server rendered before the
					 * script ran is never told the browser can do
					 * something it cannot.
					 */
					var stream = document.getElementById("chat-stream");

					if (stream) {
						stream.value = window.EventSource ? "1" : "";
					}

					setChatBusy(true);
					rememberLastQuestion(text);
					rememberDraft("");
					closeCompletion();
				}, true);

				form.addEventListener("submit", function () {
					var text = textarea.value.trim();
					var log = document.getElementById("chat-log");

					if (text !== "" && log) {
						/* The echo names the attachments the same
						 * way the stored transcript will, so the
						 * optimistic render and next week's replay
						 * are identical. */
						var echo = text;

						pendingAttachments().forEach(function (chip) {
							echo += "\n[Attached: " + chip.dataset.name
								+ " (document #" + chip.dataset.docId
								+ ")]";
						});

						if (isRecordPath(currentPagePath())) {
							echo += "\n[While viewing "
								+ currentPagePath() + "]";
						}

						appendUserEcho(log, echo);
						syncStarters();
						appendTyping(log);
						scrollChatToBottom();
					}

					window.setTimeout(function () {
						textarea.value = "";
						textarea.style.height = "auto";
						clearAttachments();
					}, 0);
				});
			}
		}

		textarea.addEventListener("keydown", function (event) {
			/* The menu, while it is open, owns these keys. */
			if (completeState) {
				if (event.key === "ArrowDown") {
					event.preventDefault();
					moveCompletion(1);
					return;
				}

				if (event.key === "ArrowUp") {
					event.preventDefault();
					moveCompletion(-1);
					return;
				}

				if (event.key === "Enter" || event.key === "Tab") {
					event.preventDefault();
					pickCompletion();
					return;
				}

				if (event.key === "Escape") {
					event.preventDefault();
					event.stopPropagation();
					closeCompletion();
					return;
				}
			}

			if (event.key === "Enter" && !event.shiftKey) {
				event.preventDefault();

				var form = textarea.closest("form");

				if (form && textarea.value.trim() !== "") {
					form.dispatchEvent(new Event("submit",
						{ bubbles: true, cancelable: true }));
				}

				return;
			}

			/* Up in an empty box recalls the last question, to fix a
			 * word and send it again. */
			if (event.key === "ArrowUp" && textarea.value === ""
			    && lastQuestion()) {
				event.preventDefault();
				textarea.value = lastQuestion();
				textarea.style.height = "auto";
				textarea.style.height = textarea.scrollHeight + "px";
				textarea.setSelectionRange(textarea.value.length,
				                           textarea.value.length);
			}
		});
	}

	/*
	 * Built with textContent, never innerHTML: this is the one place user
	 * text enters the DOM without going through the server's escaping. The
	 * markup mirrors the server's transcript render exactly, so the echo
	 * and the stored replay are indistinguishable.
	 */
	function appendUserEcho(log, text) {
		var row = document.createElement("div");
		var avatar = document.createElement("span");
		var content = document.createElement("div");
		var p = document.createElement("p");

		row.className = "msg user";
		avatar.className = "msg-avatar";
		avatar.textContent = "You";
		content.className = "msg-content";
		p.textContent = text;

		content.appendChild(p);
		row.appendChild(avatar);
		row.appendChild(content);
		log.appendChild(row);
	}

	function appendTyping(log) {
		var row = document.createElement("div");

		row.className = "msg ai typing-row";
		/* Must match VENTURE_SPARK in venture-web-server.c: this is the
		 * optimistic echo, and the server re-renders the same message. */
		row.innerHTML = "<span class=\"msg-avatar\">" + SPARK_SVG + "</span>"
			+ "<div class=\"msg-content\"><span class=\"typing\">"
			+ "<span></span><span></span><span></span></span></div>";
		log.appendChild(row);
	}

	/* The reply -- or the failure -- has arrived; the dots have done
	 * their job. */
	function clearTyping() {
		document.querySelectorAll(".typing-row").forEach(function (el) {
			el.remove();
		});
	}

	/* ------------------------------------------------------------------ */
	/* Chat attachments                                                    */
	/* ------------------------------------------------------------------ */

	function attachIdsInput() {
		return document.getElementById("chat-attach-ids");
	}

	function pendingAttachments() {
		return Array.prototype.slice.call(
			document.querySelectorAll("#chat-attachments .attach-chip"));
	}

	function syncAttachIds() {
		var input = attachIdsInput();

		if (input) {
			input.value = pendingAttachments().map(function (chip) {
				return chip.dataset.docId;
			}).join(",");
		}
	}

	function addAttachChip(id, name, textChars, isImage, file) {
		var box = document.getElementById("chat-attachments");
		var chip = document.createElement("span");
		var label = document.createElement("span");
		var remove = document.createElement("button");

		if (!box) {
			return;
		}

		chip.className = "attach-chip";
		chip.dataset.docId = String(id);
		chip.dataset.name = name;

		/*
		 * A thumbnail from the local file, not a round trip: the bytes
		 * are already in the browser, and a screenshot you can see is
		 * how you notice you attached the wrong window.
		 */
		if (isImage && file && window.URL && window.URL.createObjectURL) {
			var thumb = document.createElement("img");

			thumb.className = "attach-thumb";
			thumb.alt = "";
			thumb.src = window.URL.createObjectURL(file);
			thumb.addEventListener("load", function () {
				window.URL.revokeObjectURL(thumb.src);
			});
			chip.appendChild(thumb);
		}

		label.className = "attach-name";
		label.textContent = name;
		chip.appendChild(label);

		/*
		 * A file whose text could not be extracted still attaches -- the
		 * record is kept -- but the operator should know the model will
		 * not be able to read it. An image needs no text: the model
		 * reads the picture itself.
		 */
		if (!textChars && !isImage) {
			var warn = document.createElement("span");

			warn.className = "attach-warn";
			warn.textContent = "no text";
			warn.title = "No text could be extracted; the AI cannot "
				+ "read this file's contents";
			chip.appendChild(warn);
		}

		remove.type = "button";
		remove.className = "attach-remove";
		remove.textContent = "×";
		remove.title = "Remove attachment";
		remove.addEventListener("click", function () {
			chip.remove();
			syncAttachIds();
		});
		chip.appendChild(remove);

		box.appendChild(chip);
		syncAttachIds();
	}

	function clearAttachments() {
		var box = document.getElementById("chat-attachments");

		if (box) {
			box.innerHTML = "";
		}

		syncAttachIds();
	}

	function uploadAttachment(file) {
		var data = new FormData();

		data.append("file", file, file.name);
		data.append("organization_id", (document.getElementById("chat-organization") || {}).value || "");
		data.append("thread", (document.getElementById("chat-thread") || {}).value || "");

		return window.fetch("/ui/chat/upload", {
			method: "POST",
			body: data,
			credentials: "same-origin"
		}).then(function (response) {
			if (!response.ok) {
				return response.json().then(function (body) {
					throw new Error((body && body.error &&
						body.error.message) || "upload failed");
				}, function () {
					throw new Error("upload failed ("
						+ response.status + ")");
				});
			}

			return response.json();
		}).then(function (body) {
			addAttachChip(body.id, body.name, body.text_chars,
			              body.is_image, file);
		}).catch(function (failure) {
			toast("Could not attach " + file.name + ": "
				+ failure.message, "negative", 6000);
		});
	}

	function wireAttachments() {
		var button = document.querySelector("[data-ai-attach]");
		var input = document.getElementById("chat-attach-file");

		if (!button || !input || button.ventureWired) {
			return;
		}

		button.ventureWired = true;

		button.addEventListener("click", function () {
			input.click();
		});

		input.addEventListener("change", function () {
			Array.prototype.forEach.call(input.files, uploadAttachment);
			/* Selecting the same file again later must re-trigger
			 * change. */
			input.value = "";
		});

		/*
		 * Paste a screenshot straight into the composer. A screen
		 * capture lands on the clipboard, not on disk, and making the
		 * operator save it to a file first just to attach it is the
		 * step worth removing.
		 */
		{
			var composer = document.querySelector(".chat-input textarea");

			if (composer) {
				composer.addEventListener("paste", function (event) {
					var items = event.clipboardData
						&& event.clipboardData.items;
					var i;

					if (!items) {
						return;
					}

					for (i = 0; i < items.length; i++) {
						if (items[i].kind !== "file"
						    || items[i].type.indexOf("image/") !== 0) {
							continue;
						}

						var file = items[i].getAsFile();

						if (file) {
							/* Pasted captures are all named
							 * "image.png"; the time tells them
							 * apart in the document list. */
							event.preventDefault();
							uploadAttachment(new File([file],
								"pasted-" + Date.now() + "."
								+ (file.type.split("/")[1] || "png"),
								{ type: file.type }));
						}
					}
				});
			}
		}
	}

	/*
	 * The panel's width is measured from the right screen edge, so it is
	 * simply the window width minus the pointer's X. Clamped so it can
	 * neither collapse below a usable conversation nor swallow the page.
	 */
	function clampPanelWidth(width) {
		var max = Math.round(window.innerWidth * 0.85);

		return Math.max(320, Math.min(width, max));
	}

	function applyPanelWidth(width) {
		var el = panel();

		if (el) {
			el.style.width = clampPanelWidth(width) + "px";
		}
	}

	function wirePanelResize() {
		var handle = document.querySelector("[data-ai-resize]");
		var el = panel();

		if (!handle || !el || handle.ventureWired) {
			return;
		}

		handle.ventureWired = true;

		/* A stored width from an earlier session, reclamped because the
		 * window it was chosen in may have been wider than this one. */
		try {
			var stored = parseInt(
				window.localStorage.getItem(STORAGE_WIDTH), 10);

			if (stored > 0) {
				applyPanelWidth(stored);
			}
		} catch (e) {
			/* Default width it is. */
		}

		handle.addEventListener("pointerdown", function (event) {
			event.preventDefault();

			/* Capture keeps the drag alive when the pointer outruns
			 * the six-pixel handle, but a drag must survive capture
			 * being refused -- it just gets twitchier. */
			try {
				handle.setPointerCapture(event.pointerId);
			} catch (e) {
				/* Carry on uncaptured. */
			}

			el.classList.add("resizing");
			document.body.classList.add("ai-resizing");
		});

		handle.addEventListener("pointermove", function (event) {
			if (!el.classList.contains("resizing")) {
				return;
			}

			applyPanelWidth(window.innerWidth - event.clientX);
		});

		handle.addEventListener("pointerup", function (event) {
			if (!el.classList.contains("resizing")) {
				return;
			}

			try {
				handle.releasePointerCapture(event.pointerId);
			} catch (e) {
				/* Was never captured. */
			}

			el.classList.remove("resizing");
			document.body.classList.remove("ai-resizing");

			try {
				window.localStorage.setItem(STORAGE_WIDTH,
					String(parseInt(el.style.width, 10)));
			} catch (e) {
				/* The width holds for this page; it just will not
				 * persist. */
			}
		});

		/* Double-click puts the default back and forgets the override. */
		handle.addEventListener("dblclick", function () {
			el.style.width = "";

			try {
				window.localStorage.removeItem(STORAGE_WIDTH);
			} catch (e) {
				/* Nothing stored to forget. */
			}
		});
	}

	/* ------------------------------------------------------------------ */
	/* The agent harness                                                   */
	/* ------------------------------------------------------------------ */

	/*
	 * A session's turn, as it happens.
	 *
	 * The page already renders the stored turns; this is only the one in
	 * flight. When it finishes the page is reloaded rather than the turn
	 * being rendered here, so there is one renderer for a transcript and
	 * not two that drift.
	 */
	function wireHarness(root) {
		var live = (root || document).querySelector("[data-harness-stream]");
		var form = (root || document).querySelector("[data-harness-send]");

		if (form && !form.ventureWired) {
			form.ventureWired = true;

			/* Ctrl+Enter sends, because a prompt for an agent is often
			 * several lines and Enter has to make one. */
			form.querySelector("textarea").addEventListener("keydown",
				function (event) {
					if (event.key === "Enter" && (event.ctrlKey
					    || event.metaKey)) {
						event.preventDefault();
						form.requestSubmit
							? form.requestSubmit()
							: form.submit();
					}
				});
		}

		if (!live || live.ventureWired || !window.EventSource) {
			return;
		}

		live.ventureWired = true;

		var url = live.getAttribute("data-harness-stream");
		var text = live.querySelector("[data-harness-text]");
		var source = new EventSource(url, { withCredentials: true });

		source.addEventListener("delta", function (event) {
			live.hidden = false;
			text.textContent += event.data;
			live.scrollIntoView({ block: "end" });
		});

		source.addEventListener("done", function (event) {
			source.close();

			if (event.data && event.data !== "ok") {
				toast(event.data, "negative", 8000);
			}

			/* The turn is a record now; let the server render it. */
			window.location.reload();
		});

		source.addEventListener("error", function () {
			/* A dropped stream is not a dropped turn: the agent is
			 * still working and the page will show it on a reload. */
			source.close();
		});
	}

	/*
	 * Provider, model, effort.
	 *
	 * The three are not independent: a model belongs to a provider, and
	 * an effort level only exists for the CLI providers that take a flag
	 * for it. So the last two are filled in from /ui/models whenever the
	 * first changes, and the effort field is hidden outright when the
	 * chosen provider has none -- a control that cannot do anything is
	 * worse than no control, because it looks like it should.
	 *
	 * A provider ai-glib names no models for (ollama, whose models are
	 * whatever has been pulled locally) keeps the text box it started
	 * with, so an unknown model can still be typed. That is also what a
	 * browser without scripting gets, and it still works: the service
	 * takes a model by name.
	 */
	function wireProviderFields(root) {
		var select = (root || document).querySelector("[data-provider-select]");

		if (!select || select.ventureProviderWired) {
			return;
		}

		select.ventureProviderWired = true;

		var form = select.closest("form");
		var modelField = form.querySelector("[data-model-field]");
		var effortField = form.querySelector("[data-effort-field]");

		/*
		 * Replaces a text input with a select of what is on offer, or
		 * puts the text input back when there is nothing to offer.
		 * Rebuilt rather than repopulated because the two are different
		 * elements, and because a picker has already been wired around
		 * whichever one is there.
		 */
		function fill(field, name, options, fallback, placeholder) {
			var current = field.querySelector("[name=\"" + name + "\"]");
			var label = field.querySelector("label");
			var chosen = current ? current.value : "";
			var replacement;

			/* The themed picker wraps the control; take the wrapper
			 * with it so one is not left behind. */
			var wrapper = current && current.closest(".picker");

			if (options.length === 0) {
				replacement = document.createElement("input");
				replacement.type = "text";
				replacement.placeholder = placeholder;
			} else {
				replacement = document.createElement("select");

				var blank = document.createElement("option");

				blank.value = "";
				blank.textContent = fallback
					? fallback + " (default)"
					: "the provider's default";
				replacement.appendChild(blank);

				options.forEach(function (option) {
					var el = document.createElement("option");

					el.value = option;
					el.textContent = option;
					replacement.appendChild(el);
				});
			}

			replacement.name = name;
			replacement.setAttribute("data-" + name + "-input", "");

			/* Keep what was chosen if the new list still has it. */
			if (chosen) {
				replacement.value = chosen;
			}

			(wrapper || current).replaceWith(replacement);
			label.appendChild(replacement);
			wirePickers(field);
		}

		function refresh() {
			window.fetch("/ui/models?provider="
				+ encodeURIComponent(select.value), {
				credentials: "same-origin"
			}).then(function (response) {
				return response.ok ? response.json() : null;
			}).then(function (body) {
				if (!body) {
					return;
				}

				fill(modelField, "model", body.models || [],
				     body["default"], "the provider's default");

				var efforts = body.efforts || [];

				effortField.hidden = efforts.length === 0;

				if (efforts.length > 0) {
					fill(effortField, "effort", efforts, "medium",
					     "the provider's default");
				}
			}).catch(function () {
				/* The text boxes the page was rendered with still
				 * work; they just will not have a list. */
			});
		}

		select.addEventListener("change", refresh);
		refresh();
	}

	/* ------------------------------------------------------------------ */
	/* Pickers: a themed select, and searching for a record               */
	/* ------------------------------------------------------------------ */

	/*
	 * A native select draws its popup with the operating system, which
	 * is the one part of this interface no stylesheet reaches: on a dark
	 * theme it opens as a grey slab in somebody else's font, and with
	 * thirty record types in it there is nothing to type into.
	 *
	 * So the select stays, hidden, and keeps being what the form posts
	 * and what every existing handler reads. In front of it goes a
	 * button and a panel drawn from the same tokens as everything else,
	 * with a filter box once there are enough options to lose one in.
	 * Without scripting the native control is simply still there.
	 */
	var PICKER_SEARCH_THRESHOLD = 7;

	var openPicker = null;

	/*
	 * Floating panels are positioned against the viewport, not against
	 * the thing that opened them.
	 *
	 * A card clips its contents -- it has to, or a table's corners
	 * escape it -- so a panel laid out inside one is cut off at the
	 * card's edge. Measured once on open: the type list showed two of
	 * sixty options. Fixed positioning leaves every clipping context
	 * behind, at the cost of having to do the arithmetic here.
	 */
	function placeFloating(panel, anchor) {
		var rect = anchor.getBoundingClientRect();
		var room = window.innerHeight - rect.bottom;

		panel.style.position = "fixed";
		panel.style.left = Math.round(rect.left) + "px";
		panel.style.minWidth = Math.round(rect.width) + "px";

		/* Below when there is room for a usable list, above when the
		 * control is near the bottom of the window. */
		if (room < 180 && rect.top > room) {
			panel.style.top = "auto";
			panel.style.bottom = Math.round(window.innerHeight - rect.top + 2)
				+ "px";
			panel.style.maxHeight = Math.round(rect.top - 12) + "px";
		} else {
			panel.style.bottom = "auto";
			panel.style.top = Math.round(rect.bottom + 2) + "px";
			panel.style.maxHeight = Math.round(room - 12) + "px";
		}
	}

	function closePicker() {
		if (!openPicker) {
			return;
		}

		openPicker.wrap.classList.remove("open");
		openPicker.panel.hidden = true;
		openPicker = null;
	}

	function pickerLabel(select) {
		var option = select.options[select.selectedIndex];

		return option ? option.textContent : "";
	}

	/*
	 * A reference that must share the record's parent -- "Attention of"
	 * on an invoice -- offers only the options under the parent chosen in
	 * the same form. Runs before the pickers are built, and again on every
	 * change of the parent; the save refuses a mismatch regardless.
	 */
	function wireSameParent(root) {
		(root || document).querySelectorAll("select[data-same-parent]")
			.forEach(function (select) {
				var form = select.closest("form");
				var parent = form && form.querySelector("[name=\""
					+ select.getAttribute("data-same-parent") + "\"]");

				if (!parent || select.ventureSameParent) {
					return;
				}

				select.ventureSameParent = true;

				function narrow() {
					var chosen = parent.value;

					Array.prototype.forEach.call(select.options, function (o) {
						if (o.value) {
							o.hidden = !!chosen && o.dataset.parent !== chosen;
							o.disabled = o.hidden;
						}
					});

					if (select.selectedOptions[0] && select.selectedOptions[0].hidden) {
						select.value = "";
						select.dispatchEvent(new Event("change", { bubbles: true }));
					}
				}

				parent.addEventListener("change", narrow);
				narrow();
			});
	}

	function wirePickers(root) {
		(root || document).querySelectorAll("select").forEach(function (select) {
			if (select.venturePicker || select.multiple
			    || select.hasAttribute("data-no-picker")) {
				return;
			}

			select.venturePicker = true;
			buildPicker(select);
		});
	}

	function buildPicker(select) {
		var wrap = document.createElement("span");
		var button = document.createElement("button");
		var panel = document.createElement("div");
		var filter = document.createElement("input");
		var list = document.createElement("div");
		var cursor = 0;

		wrap.className = "picker";
		button.type = "button";
		button.className = "picker-button";
		button.setAttribute("aria-haspopup", "listbox");
		panel.className = "picker-panel";
		panel.hidden = true;
		filter.type = "search";
		filter.className = "picker-filter";
		filter.placeholder = "Filter\u2026";
		filter.setAttribute("aria-label", "Filter options");
		list.className = "picker-list";
		list.setAttribute("role", "listbox");

		/* A record is found by typing, however few there are today;
		 * a short list of fixed choices needs no box. */
		var searchable = select.hasAttribute("data-picker-search")
			|| select.options.length > PICKER_SEARCH_THRESHOLD;

		if (searchable) {
			panel.appendChild(filter);
		}

		panel.appendChild(list);

		/* The select keeps its place in the form and its name; it is
		 * only taken out of the tab order and out of sight. */
		select.parentNode.insertBefore(wrap, select);
		wrap.appendChild(select);
		wrap.appendChild(button);
		wrap.appendChild(panel);
		select.classList.add("picker-native");
		select.tabIndex = -1;

		function syncButton() {
			button.textContent = pickerLabel(select);
			button.disabled = select.disabled;
		}

		/* A script that sets the value -- a customer choosing its only
		 * contact -- says so with a change event; the label follows. */
		select.addEventListener("change", syncButton);

		function rows() {
			return Array.prototype.slice.call(
				list.querySelectorAll(".picker-option:not([hidden])"));
		}

		function highlight(index) {
			var visible = rows();

			if (visible.length === 0) {
				return;
			}

			cursor = Math.max(0, Math.min(index, visible.length - 1));

			visible.forEach(function (row, i) {
				row.classList.toggle("active", i === cursor);

				if (i === cursor && row.scrollIntoView) {
					row.scrollIntoView({ block: "nearest" });
				}
			});
		}

		function choose(row) {
			select.selectedIndex = parseInt(row.dataset.index, 10);
			syncButton();
			closePicker();
			button.focus();

			/* Everything already listening to this select -- the widget
			 * editor, the board's move form, the bulk bar -- hears the
			 * same event it would have heard from the native one. */
			select.dispatchEvent(new Event("change", { bubbles: true }));
		}

		function build() {
			var group = null;

			list.innerHTML = "";

			Array.prototype.forEach.call(select.options, function (option, i) {
				var row = document.createElement("div");
				var parent = option.parentNode;

				/* Options under an <optgroup> -- a plan's prices --
				 * are listed under its label, as the native menu does. */
				if (parent && parent.tagName === "OPTGROUP" && parent !== group
				    && !option.hidden && !option.disabled) {
					var heading = document.createElement("div");

					group = parent;
					heading.className = "picker-group";
					heading.textContent = parent.label;
					list.appendChild(heading);
				}

				/* A hidden option is one the page has ruled out -- a
				 * contact at another customer -- and must not be
				 * offered here either. */
				if (option.hidden || option.disabled) {
					return;
				}

				row.className = "picker-option"
					+ (i === select.selectedIndex ? " selected" : "");
				row.setAttribute("role", "option");
				row.dataset.index = String(i);
				row.textContent = option.textContent;
				row.addEventListener("mousedown", function (event) {
					event.preventDefault();
					choose(row);
				});
				list.appendChild(row);
			});
		}

		function applyFilter() {
			var needle = filter.value.trim().toLowerCase();

			list.querySelectorAll(".picker-option").forEach(function (row) {
				row.hidden = needle !== ""
					&& row.textContent.toLowerCase().indexOf(needle) === -1;
			});

			highlight(0);
		}

		function open() {
			if (select.disabled) {
				return;
			}

			closePicker();
			build();
			filter.value = "";
			applyFilter();
			panel.hidden = false;
			placeFloating(panel, button);
			wrap.classList.add("open");
			openPicker = { wrap: wrap, panel: panel };

			var chosen = rows().findIndex(function (row) {
				return parseInt(row.dataset.index, 10) === select.selectedIndex;
			});

			highlight(chosen < 0 ? 0 : chosen);

			if (panel.contains(filter)) {
				filter.focus();
			}
		}

		button.addEventListener("click", function () {
			if (openPicker && openPicker.wrap === wrap) {
				closePicker();
			} else {
				open();
			}
		});

		filter.addEventListener("input", applyFilter);

		wrap.addEventListener("keydown", function (event) {
			if (panel.hidden) {
				if (event.key === "ArrowDown" || event.key === "Enter"
				    || event.key === " ") {
					event.preventDefault();
					open();
				} else if (searchable && event.key.length === 1
				           && !event.ctrlKey && !event.metaKey && !event.altKey) {
					/* Typing on a closed picker opens it already
					 * filtered by what was typed. */
					event.preventDefault();
					open();
					filter.value = event.key;
					applyFilter();
				}

				return;
			}

			if (event.key === "ArrowDown") {
				event.preventDefault();
				highlight(cursor + 1);
			} else if (event.key === "ArrowUp") {
				event.preventDefault();
				highlight(cursor - 1);
			} else if (event.key === "Enter") {
				event.preventDefault();

				var visible = rows();

				if (visible[cursor]) {
					choose(visible[cursor]);
				}
			} else if (event.key === "Escape") {
				event.preventDefault();
				closePicker();
				button.focus();
			}
		});

		/* A change made to the select by anything else -- a form reset,
		 * a script setting a value -- must show on the button. */
		select.addEventListener("change", syncButton);

		syncButton();
	}

	/*
	 * Searching for the record to link to.
	 *
	 * The form posts a numeric id and always did. What this puts in
	 * front of it is a box that searches the type chosen beside it, so
	 * the id is picked from a list of real records rather than copied
	 * out of another tab and hopefully typed correctly.
	 */
	function wireRecordPickers(root) {
		(root || document).querySelectorAll("[data-record-pick]")
			.forEach(function (host) {
				if (host.ventureWired) {
					return;
				}

				host.ventureWired = true;
				buildRecordPicker(host);
			});
	}

	function buildRecordPicker(host) {
		var hidden = host.querySelector("input[type=number], input[type=hidden]");
		var form = host.closest("form");
		var typeName = host.getAttribute("data-type-field");
		var fixedType = host.getAttribute("data-type");
		var organization = host.getAttribute("data-organization");
		var typeSelect = form && typeName
			? form.querySelector("[name=\"" + typeName + "\"]")
			: null;
		/*
		 * A reference picker past its bound (data-record-lookup) brings
		 * its own box: the one a person types a name or a #id into with
		 * scripting off, which the server resolves when it is posted.
		 * Here it becomes the search; once a match is picked it stops
		 * posting, so the hidden id is the whole answer and a filter's
		 * URL reads ?company_id=12 as it always did.
		 */
		var lookup = host.querySelector("input[data-record-lookup]");
		var lookupName = lookup ? lookup.getAttribute("name") : null;
		var search = lookup || document.createElement("input");
		var results = document.createElement("div");
		var chosen = document.createElement("span");
		var timer = null;

		if (!hidden) {
			return;
		}

		if (!lookup) {
			search.type = "search";
			search.placeholder = "Search\u2026";
			search.setAttribute("aria-label", "Search for a record to link");
		}

		search.classList.add("record-search");
		results.className = "record-results";
		results.hidden = true;
		chosen.className = "record-chosen";
		chosen.hidden = true;

		/*
		 * The number box is what the form posts and stays in the DOM,
		 * but it is no longer something to type into: the search takes
		 * a number as readily as a name, so two boxes for one value
		 * was only ever a question about which of them counted.
		 */
		hidden.classList.add("record-id");
		host.classList.add("searchable");

		if (!lookup) {
			host.appendChild(search);
			host.appendChild(chosen);
		}

		host.appendChild(results);

		/* Drawn with a record chosen: its box says "#12 ...", and need
		 * not post until somebody types into it. */
		if (lookup && hidden.value
		    && lookup.value.indexOf("#" + hidden.value) === 0) {
			lookup.removeAttribute("name");
		}

		function clearChoice() {
			hidden.value = "";
			chosen.hidden = true;
			chosen.textContent = "";

			/* Typed, not picked: the server resolves what was typed. */
			if (lookup && lookupName) {
				lookup.setAttribute("name", lookupName);
			}
		}

		function pick(item) {
			hidden.value = String(item.id);

			if (lookup) {
				lookup.value = "#" + item.id + " " + item.label;
				lookup.removeAttribute("name");
			} else {
				chosen.textContent = "#" + item.id + " " + item.label;
				chosen.hidden = false;
				search.value = "";
			}

			results.hidden = true;
			results.innerHTML = "";
			hidden.dispatchEvent(new Event("change", { bubbles: true }));
		}

		function render(items, more) {
			results.innerHTML = "";

			if (items.length === 0) {
				var empty = document.createElement("div");

				empty.className = "record-result muted";
				empty.textContent = "Nothing matches";
				results.appendChild(empty);
				placeFloating(results, search);
				results.hidden = false;
				return;
			}

			items.forEach(function (item) {
				var row = document.createElement("div");
				var id = document.createElement("span");

				row.className = "record-result";
				id.className = "record-result-id";
				id.textContent = "#" + item.id;
				row.appendChild(id);
				row.appendChild(document.createTextNode(item.label));
				row.addEventListener("mousedown", function (event) {
					event.preventDefault();
					pick(item);
				});
				results.appendChild(row);
			});

			/* The search answers a few at a time: say there are more. */
			if (more) {
				var rest = document.createElement("div");

				rest.className = "record-result muted";
				rest.textContent = "More match \u2014 keep typing";
				results.appendChild(rest);
			}

			placeFloating(results, search);
			results.hidden = false;
		}

		function search_now() {
			var type = fixedType || (typeSelect ? typeSelect.value : "");
			var text = search.value.trim();

			if (!type) {
				return;
			}

			window.fetch("/ui/records/search?type="
				+ encodeURIComponent(type) + "&q=" + encodeURIComponent(text)
				+ (organization ? "&organization_id=" + encodeURIComponent(organization) : ""), {
				credentials: "same-origin"
			}).then(function (response) {
				return response.ok ? response.json() : { items: [] };
			}).then(function (body) {
				render(body.items || [], !!body.more);
			}).catch(function () {
				results.hidden = true;
			});
		}

		search.addEventListener("input", function () {
			clearChoice();
			window.clearTimeout(timer);
			timer = window.setTimeout(search_now, 160);
		});

		search.addEventListener("focus", search_now);

		search.addEventListener("blur", function () {
			window.setTimeout(function () {
				results.hidden = true;
			}, 150);
		});

		/* A different type is a different set of records; whatever was
		 * chosen under the old one is not it. */
		if (typeSelect) {
			typeSelect.addEventListener("change", function () {
				clearChoice();
				results.hidden = true;
				results.innerHTML = "";
			});
		}
	}

	/* ------------------------------------------------------------------ */
	/* The automation rules editor                                         */
	/* ------------------------------------------------------------------ */

	/*
	 * Line numbers and as-you-type diagnostics for the pod DSL. The
	 * diagnostics come from the server's real parser -- the same one that
	 * loads the file -- so an error shown here is an error that would
	 * have broken the reload, caught while it is still a keystroke away
	 * from fixed.
	 */
	function wirePodEditor() {
		var form = document.querySelector("[data-pod-editor]");

		if (!form || form.ventureEditorWired) {
			return;
		}

		form.ventureEditorWired = true;

		var textarea = form.querySelector("textarea.code-input");
		var gutter = form.querySelector(".code-gutter");
		var status = document.getElementById("pod-diagnostics");
		var url = status && status.dataset.validateUrl;
		var timer = null;

		function renumber() {
			if (!gutter) {
				return;
			}

			var count = textarea.value.split("\n").length;
			var numbers = [];

			for (var i = 1; i <= count; i++) {
				numbers.push(i);
			}

			gutter.textContent = numbers.join("\n");
		}

		function markLine(line) {
			/* The gutter is plain text; the marked line becomes the
			 * one element in it. */
			if (!gutter || !line) {
				return;
			}

			var count = textarea.value.split("\n").length;
			var html = "";

			for (var i = 1; i <= count; i++) {
				html += (i === line)
					? "<span class=\"bad-line\">" + i + "</span>\n"
					: i + "\n";
			}

			gutter.innerHTML = html;
		}

		function validate() {
			if (!url || !status) {
				return;
			}

			var data = new URLSearchParams();

			data.set("source", textarea.value);

			window.fetch(url, {
				method: "POST",
				headers: { "Content-Type":
					"application/x-www-form-urlencoded" },
				body: data.toString(),
				credentials: "same-origin"
			}).then(function (response) {
				return response.json();
			}).then(function (body) {
				if (body.ok) {
					/* .editor-status.ok already carries the colour; a dingbat
					 * check on top of it renders in whatever font the browser
					 * falls back to for U+2713, which is rarely this one. */
					status.textContent = "Parses cleanly.";
					status.className = "editor-status ok";
					renumber();
				} else {
					status.textContent = body.message
						|| "Does not parse.";
					status.className = "editor-status bad";

					var match = /line\s+(\d+)/i.exec(
						body.message || "");

					if (match) {
						markLine(parseInt(match[1], 10));
					}
				}
			}).catch(function () {
				/* Validation is advice; losing it must not make
				 * the editor feel broken. */
			});
		}

		textarea.addEventListener("input", function () {
			renumber();
			window.clearTimeout(timer);
			timer = window.setTimeout(validate, 700);
		});

		textarea.addEventListener("scroll", function () {
			if (gutter) {
				gutter.scrollTop = textarea.scrollTop;
			}
		});

		/* Tab inserts a tab; losing focus to the next button is not
		 * what anybody editing code means by it. */
		textarea.addEventListener("keydown", function (event) {
			if (event.key === "Tab") {
				event.preventDefault();

				var start = textarea.selectionStart;
				var end = textarea.selectionEnd;

				textarea.value = textarea.value.slice(0, start)
					+ "\t" + textarea.value.slice(end);
				textarea.selectionStart = start + 1;
				textarea.selectionEnd = start + 1;
				renumber();
			}
		});

		renumber();

		if (textarea.value.trim() !== "") {
			validate();
		}
	}

	/* ------------------------------------------------------------------ */
	/* The LQL query bar (docs/lql.org, "Filter bars")                     */
	/* ------------------------------------------------------------------ */

	/*
	 * The bar is a plain GET form, and works as one with scripting off:
	 * the server checks the filter and draws any problem under it. This
	 * adds the editor help while typing: GET <data-lql-assist>&q=&at=
	 * answers the status line as the page would draw it (the filter
	 * highlighted, or the problem with its caret) and the completions at
	 * the cursor, which open in a listbox under the input.
	 *
	 * Offsets are the browser's own, UTF-16 units: the cursor goes out as
	 * selectionStart and every start and end comes back the same way.
	 */
	function wireQueryBar(input) {
		var assist = input.getAttribute("data-lql-assist");
		var base = input.getAttribute("data-lql-base") || "";
		var list = document.getElementById(input.getAttribute("aria-controls"));
		var status = document.getElementById(input.getAttribute("aria-describedby"));
		var timer = null;
		var pending = null;
		var items = [];
		var active = -1;
		var wantList = false;

		if (!assist || !list || !status) {
			return;
		}

		function close() {
			list.hidden = true;
			list.textContent = "";
			items = [];
			active = -1;
			input.setAttribute("aria-expanded", "false");
			input.removeAttribute("aria-activedescendant");
		}

		function highlight(index) {
			var options = list.querySelectorAll("[role=option]");
			var i;

			active = index;

			for (i = 0; i < options.length; i++) {
				options[i].setAttribute("aria-selected", i === index ? "true" : "false");
			}

			if (index >= 0 && options[index]) {
				input.setAttribute("aria-activedescendant", options[index].id);
				options[index].scrollIntoView({ block: "nearest" });
			} else {
				input.removeAttribute("aria-activedescendant");
			}
		}

		/* Writes a candidate over the range it replaces, and asks again:
		 * after a field, the operators and values come next. */
		function accept(index) {
			var item = items[index];
			var text = input.value;
			var caret;

			if (!item) {
				return;
			}

			input.value = text.slice(0, item.start) + item.insert + text.slice(item.end);
			caret = item.start + item.insert.length;
			input.focus();
			input.setSelectionRange(caret, caret);
			close();
			wantList = true;
			schedule(0);
		}

		function render(completions) {
			var i;

			close();
			items = completions || [];

			if (items.length === 0) {
				return;
			}

			for (i = 0; i < items.length; i++) {
				var option = document.createElement("li");
				var label = document.createElement("span");
				var kind = document.createElement("span");
				var detail = document.createElement("span");

				option.id = input.id + "-option-" + i;
				option.className = "query-bar-option";
				option.setAttribute("role", "option");
				option.setAttribute("aria-selected", "false");
				label.className = "label";
				label.textContent = items[i].label;
				kind.className = "kind";
				kind.textContent = items[i].kind;
				option.appendChild(kind);
				option.appendChild(label);

				if (items[i].detail) {
					detail.className = "detail";
					detail.textContent = items[i].detail;
					option.appendChild(detail);
				}

				/* mousedown, so the input keeps focus and its caret. */
				option.addEventListener("mousedown", (function (index) {
					return function (event) {
						event.preventDefault();
						accept(index);
					};
				}(i)));
				list.appendChild(option);
			}

			list.hidden = false;
			input.setAttribute("aria-expanded", "true");
		}

		function ask() {
			var url = assist
				+ "&q=" + encodeURIComponent(input.value)
				+ "&at=" + (input.selectionStart === null ? input.value.length : input.selectionStart)
				+ "&base=" + encodeURIComponent(base);
			var mine = {};

			pending = mine;
			window.fetch(url, {
				credentials: "same-origin",
				headers: { "Accept": "application/json" }
			}).then(function (response) {
				return response.ok ? response.json() : null;
			}).then(function (answer) {
				/* Only the latest answer: an older one arriving late
				 * would draw a problem the text no longer has. */
				if (!answer || pending !== mine) {
					return;
				}

				status.innerHTML = answer.status;
				input.classList.toggle("has-problem", !!answer.problem);

				if (answer.problem) {
					input.setAttribute("aria-invalid", "true");
				} else {
					input.removeAttribute("aria-invalid");
				}

				if (wantList && document.activeElement === input) {
					render(answer.completions);
				}
			}).catch(function () {
				/* Help, not function: the form still submits. */
			});
		}

		function schedule(delay) {
			window.clearTimeout(timer);
			timer = window.setTimeout(ask, delay);
		}

		input.addEventListener("input", function () {
			wantList = true;
			schedule(150);
		});

		input.addEventListener("keydown", function (event) {
			var open = !list.hidden && items.length > 0;

			if (event.key === " " && event.ctrlKey) {
				event.preventDefault();
				wantList = true;
				schedule(0);
				return;
			}

			if (!open) {
				return;
			}

			if (event.key === "ArrowDown") {
				event.preventDefault();
				highlight((active + 1) % items.length);
			} else if (event.key === "ArrowUp") {
				event.preventDefault();
				highlight(active <= 0 ? items.length - 1 : active - 1);
			} else if ((event.key === "Enter" || event.key === "Tab") && active >= 0) {
				/* Enter with nothing chosen submits the form, as it
				 * would without the list. */
				event.preventDefault();
				accept(active);
			} else if (event.key === "Escape") {
				event.preventDefault();
				event.stopPropagation();
				wantList = false;
				close();
			}
		});

		input.addEventListener("blur", function () {
			wantList = false;
			window.setTimeout(close, 120);
		});
	}

	function wireQueryBars(root) {
		root.querySelectorAll("[data-lql-bar]").forEach(function (input) {
			if (input.getAttribute("data-lql-wired") === "1") {
				return;
			}

			input.setAttribute("data-lql-wired", "1");
			wireQueryBar(input);
		});
	}

	/* ------------------------------------------------------------------ */
	/* Keyboard shortcuts                                                  */
	/* ------------------------------------------------------------------ */

	function isTyping(target) {
		var tag = target.tagName;

		return tag === "INPUT" || tag === "TEXTAREA" || tag === "SELECT"
			|| target.isContentEditable;
	}

	function wireShortcuts() {
		document.addEventListener("keydown", function (event) {
			/* Escape always works, including from inside the composer, so
			 * there is a reliable way out of the panel. */
			if (event.key === "Escape") {
				var open = document.querySelector(".modal-backdrop");

				if (openPicker) {
					closePicker();
					return;
				}

				if (paletteState) {
					closePalette();
					return;
				}

				if (open) {
					open.remove();
					return;
				}

				if (panel() && panel().classList.contains("open")) {
					setPanelOpen(false);
					return;
				}
			}

			/* Ctrl+/ toggles the panel from anywhere, typing or not. */
			if (event.key === "/" && (event.ctrlKey || event.metaKey)) {
				event.preventDefault();
				togglePanel();
				return;
			}

			/* Ctrl+K opens the palette from anywhere, like every other
			 * tool with a command bar. The sidebar search box stays for
			 * a browser without scripting. */
			if (event.key === "k" && (event.ctrlKey || event.metaKey)) {
				event.preventDefault();
				openPalette();
				return;
			}

			if (isTyping(event.target)) {
				return;
			}

			/* Two-key jumps: g then a letter, within a second. */
			if (pendingGo && Date.now() - pendingGo < 1000) {
				var jumps = {
					i: "/inbox", t: "/tickets", d: "/", r: "/runs",
					s: "/sprints", f: "/factory", v: "/views",
					b: "/dashboards"
				};

				pendingGo = 0;

				if (jumps[event.key]) {
					event.preventDefault();
					window.location.href = jumps[event.key];
					return;
				}
			}

			if (event.key === "g") {
				pendingGo = Date.now();
				return;
			}

			/* c makes a new one of whatever the page lists. */
			if (event.key === "c") {
				var create = document.querySelector(
					".page-actions a.btn-primary[href$=\"/new\"]");

				if (create) {
					event.preventDefault();
					window.location.href = create.getAttribute("href");
				}

				return;
			}

			if (event.key === "j" || event.key === "k" || event.key === "x"
			    || event.key === "Enter") {
				if (moveListCursor(event.key)) {
					event.preventDefault();
				}

				return;
			}

			if (event.key === "/") {
				var search = document.querySelector("[data-search-input]")
					|| document.querySelector("[data-global-search]");

				if (search) {
					event.preventDefault();
					search.focus();
					search.select();
				}

				return;
			}

			if (event.key === "?") {
				event.preventDefault();
				showShortcuts();
				return;
			}

			if (event.key === "t") {
				cycleTheme();
			}
		});
	}

	function showShortcuts() {
		var rows = [
			["Ctrl + K", "Command palette: pages, records, new\u2026"],
			["/", "Focus search"],
			["g i", "Inbox"],
			["g t", "Tickets"],
			["g r", "Runs"],
			["g s", "Sprints"],
			["g d", "Home"],
			["c", "New record, on a list"],
			["j / k", "Move down / up a list"],
			["x", "Select the row, for a bulk edit"],
			["Enter", "Open the row"],
			["Ctrl + /", "Toggle the AI panel"],
			["/help", "In the assistant: slash commands"],
			["t", "Cycle theme"],
			["Esc", "Close dialog or panel"],
			["?", "This list"]
		];

		/* Each key gets its own <kbd>, so "Ctrl + K" renders as two
		 * keycaps with a separator rather than one wide slab. */
		var body = rows.map(function (row) {
			var keys = row[0].split(" + ").map(function (key) {
				return "<kbd>" + key + "</kbd>";
			}).join(" + ");

			return "<tr><td>" + keys + "</td><td>" + row[1] + "</td></tr>";
		}).join("");

		openModal("Keyboard shortcuts",
			"<table class=\"data\"><tbody>" + body + "</tbody></table>");
	}

	/* ------------------------------------------------------------------ */
	/* Modals                                                              */
	/* ------------------------------------------------------------------ */

	function openModal(title, bodyHtml, footHtml) {
		var backdrop = document.createElement("div");

		backdrop.className = "modal-backdrop";
		backdrop.innerHTML =
			"<div class=\"modal\" role=\"dialog\" aria-modal=\"true\">" +
			"<div class=\"modal-head\"><h2>" + title + "</h2>" +
			"<button class=\"btn btn-ghost btn-icon\" data-modal-close " +
			"aria-label=\"Close\">&times;</button></div>" +
			"<div class=\"modal-body\">" + bodyHtml + "</div>" +
			(footHtml ? "<div class=\"modal-foot\">" + footHtml + "</div>" : "") +
			"</div>";

		backdrop.addEventListener("click", function (event) {
			if (event.target === backdrop
			    || event.target.hasAttribute("data-modal-close")) {
				backdrop.remove();
			}
		});

		document.body.appendChild(backdrop);

		if (window.htmx) {
			window.htmx.process(backdrop);
		}

		return backdrop;
	}

	/* ------------------------------------------------------------------ */
	/* Tables                                                              */
	/* ------------------------------------------------------------------ */

	/*
	 * Clicking a row navigates to it, unless the click landed on a control
	 * inside the row -- otherwise a delete button would also open the
	 * record it just removed.
	 */
	/*
	 * Copy-to-clipboard buttons.
	 *
	 * Delegated from the document rather than wired per element, because
	 * the run card and every other fragment re-renders itself on a poll
	 * and per-element listeners would be lost on the first swap.
	 *
	 * The value lives in data-copy rather than in the button's text, so
	 * the label can read "Copy" while the payload is a whole git command.
	 * Whatever is copied is also rendered beside the button as selectable
	 * text: the clipboard API needs a secure context and permission, and
	 * over plain http on a LAN address it simply is not there. Falling
	 * back to something a person can select by hand beats a button that
	 * silently does nothing.
	 */
	function wireCopyButtons() {
		document.addEventListener("click", function (event) {
			var button = event.target.closest("[data-copy]");
			var value;

			if (!button) {
				return;
			}

			event.preventDefault();
			value = button.getAttribute("data-copy");

			if (!value) {
				return;
			}

			if (navigator.clipboard && navigator.clipboard.writeText) {
				navigator.clipboard.writeText(value).then(function () {
					toast("Copied", "ok");
				}, function () {
					toast("Could not copy; select it instead", "warn");
				});

				return;
			}

			toast("Select the text to copy it", "warn");
		});
	}

	/*
	 * Copy and Copy as Markdown on a ticket's description card.
	 *
	 * "text" copies what the reader sees -- the rendered body's innerText,
	 * which follows the layout, so paragraphs and list items keep their
	 * breaks and no syntax is left. "markdown" copies the source the
	 * server escaped into the card's <template data-copy-source>, whose
	 * textContent is the stored text again.
	 *
	 * The clipboard API exists only in a secure context, and VENTURE is
	 * often opened over plain http on a tailnet, so without it (or when
	 * it refuses) a hidden textarea and execCommand("copy") stand in.
	 * When both fail the button says so and a toast says why; a copy
	 * button that silently does nothing is worse than none. Delegated
	 * from the document, so a card that is swapped keeps working.
	 */
	function copyByTextarea(value) {
		var area = document.createElement("textarea");
		var active = document.activeElement;
		var copied = false;

		area.value = value;
		area.setAttribute("readonly", "");
		area.style.position = "fixed";
		area.style.top = "0";
		area.style.left = "0";
		area.style.width = "1px";
		area.style.height = "1px";
		area.style.opacity = "0";
		document.body.appendChild(area);
		area.select();

		try {
			copied = document.execCommand("copy");
		} catch (e) {
			copied = false;
		}

		document.body.removeChild(area);

		/* Selecting the textarea took the focus from the button. */
		if (active && active.focus) {
			active.focus();
		}

		return copied;
	}

	/*
	 * The text a rendered body shows. innerText follows the layout, but a
	 * list item's number or bullet is a ::marker and never part of it, so
	 * "1. Run this" would copy as "Run this". Each marker is written in as
	 * text for the read and taken out again before anything paints.
	 */
	function shownText(body) {
		var added = [];
		var text;

		body.querySelectorAll("li").forEach(function (item) {
			var list = item.parentNode;
			var mark = document.createElement("span");

			if (list && list.tagName === "OL") {
				mark.textContent = ((list.start || 1)
					+ Array.prototype.indexOf.call(list.children, item)) + ". ";
			} else {
				mark.textContent = "\u2022 ";
			}

			item.insertBefore(mark, item.firstChild);
			added.push(mark);
		});

		text = body.innerText;
		added.forEach(function (mark) {
			mark.parentNode.removeChild(mark);
		});

		return text.replace(/\s+$/, "");
	}

	function wireContentCopy() {
		document.addEventListener("click", function (event) {
			var button = event.target.closest("[data-copy-content]");
			var card;
			var value = null;
			var label;

			if (!button) {
				return;
			}

			event.preventDefault();
			card = button.closest(".card");

			if (button.ventureLabel === undefined) {
				button.ventureLabel = button.textContent;
			}

			label = button.ventureLabel;

			if (card && button.getAttribute("data-copy-content") === "markdown") {
				var source = card.querySelector("template[data-copy-source]");

				if (source) {
					value = source.content.textContent;
				}
			} else if (card) {
				var body = card.querySelector(".card-body");

				if (body) {
					value = shownText(body);
				}
			}

			function settle(ok) {
				window.clearTimeout(button.ventureCopyTimer);
				button.textContent = ok ? "Copied" : "Copy failed";
				button.ventureCopyTimer = window.setTimeout(function () {
					button.textContent = label;
				}, 1500);

				if (!ok) {
					toast("Could not copy: this browser refused the clipboard", "negative");
				}
			}

			if (value === null) {
				settle(false);
				return;
			}

			if (navigator.clipboard && navigator.clipboard.writeText) {
				navigator.clipboard.writeText(value).then(function () {
					settle(true);
				}, function () {
					settle(copyByTextarea(value));
				});

				return;
			}

			settle(copyByTextarea(value));
		});
	}

	function wireRowLinks(root) {
		(root || document).querySelectorAll("tr[data-href]").forEach(function (row) {
			if (row.ventureRowWired) {
				return;
			}

			row.ventureRowWired = true;
			row.style.cursor = "pointer";

			row.addEventListener("click", function (event) {
				if (event.target.closest("a, button, input, select, label")) {
					return;
				}

				window.location.href = row.getAttribute("data-href");
			});
		});
	}

	/* ------------------------------------------------------------------ */
	/* Server-driven notifications                                         */
	/* ------------------------------------------------------------------ */

	/*
	 * The server raises these with the HX-Trigger response header, so a
	 * handler that finished an automation or staged an AI write can surface
	 * that in the UI without the page having to poll for it.
	 */
	function wireServerEvents() {
		document.body.addEventListener("venture:notify", function (event) {
			toast(event.detail.message || "Done",
			      event.detail.kind || "positive");
		});

		document.body.addEventListener("venture:confirmation", function (event) {
			toast((event.detail.summary || "A change is waiting for approval")
			      + " — review it in the AI panel", "warning", 8000);
			setPanelOpen(true);
		});

		document.body.addEventListener("venture:refresh", function () {
			window.location.reload();
		});

		document.body.addEventListener("htmx:afterSwap", function (event) {
			wireRowLinks(event.detail && event.detail.target);
			wireSameParent(event.detail && event.detail.target);
			wirePickers(event.detail && event.detail.target);
			wireRecordPickers(event.detail && event.detail.target);
			wireComposer();
			wireAssist(document);
			clearTyping();

			/* The server may have OOB-swapped the hidden thread field;
			 * whatever it says now is the conversation to resume. */
			syncThreadFromInput();

			/* The runtime raises the event on the element that asked --
			 * the composer, the list button -- and names what it swapped
			 * in detail.target. The log is what matters here. */
			var swapped = (event.detail && event.detail.target) || event.target;

			if (swapped.closest && swapped.closest(".chat-log")) {
				var streaming = swapped.querySelector("[data-chat-stream]");

				syncStarters();
				wireReplyTools(swapped);
				wireChatStream(swapped);
				scrollChatToBottom();

				/*
				 * A placeholder is not an answer: the composer stays
				 * held and the launcher stays quiet until the stream
				 * says the turn is over.
				 */
				if (!streaming) {
					setChatBusy(false);

					if (swapped.querySelector(".msg.ai")) {
						notifyIfPanelClosed();
					}
				}
			}
		});

		document.body.addEventListener("htmx:sseMessage", function () {
			scrollChatToBottom();
		});

		document.body.addEventListener("htmx:responseError", function (event) {
			var status = event.detail && event.detail.status;

			clearTyping();
			setChatBusy(false);

			/* A 422 carries field-level validation messages that the
			 * server has already rendered into the form, so it should not
			 * also raise a toast. Anything else is worth surfacing. */
			if (status && status !== 422) {
				toast("Request failed (" + status + ")", "negative");
			}
		});

		document.body.addEventListener("htmx:sendError", function () {
			clearTyping();
			setChatBusy(false);
			toast("Cannot reach the server", "negative", 6000);
		});
	}

	/* ------------------------------------------------------------------ */
	/* The command palette                                                 */
	/* ------------------------------------------------------------------ */

	/*
	 * One box that goes anywhere: pages, record types with their New,
	 * and records by name. What it offers comes from /api/v1/palette,
	 * which reads the same navigation table the sidebar does, so the
	 * two cannot disagree about what exists. The last few picks are
	 * kept per browser and offered first on an empty box.
	 */
	var paletteState = null;

	function recentPicks() {
		try {
			return JSON.parse(window.localStorage.getItem(STORAGE_RECENT)
			                  || "[]");
		} catch (e) {
			return [];
		}
	}

	function rememberPick(item) {
		try {
			var list = recentPicks().filter(function (entry) {
				return entry.url !== item.url;
			});

			list.unshift({ label: item.label, url: item.url, kind: item.kind });
			window.localStorage.setItem(STORAGE_RECENT,
			                            JSON.stringify(list.slice(0, 8)));
		} catch (e) {
			/* Nothing to remember with. */
		}
	}

	function closePalette() {
		if (paletteState) {
			paletteState.backdrop.remove();
			paletteState = null;
		}
	}

	function openPalette() {
		if (paletteState) {
			paletteState.input.focus();
			return;
		}

		var backdrop = document.createElement("div");

		backdrop.className = "palette-backdrop";
		backdrop.innerHTML =
			"<div class=\"palette\" role=\"dialog\" aria-modal=\"true\">" +
			"<input class=\"palette-input\" type=\"text\" " +
			"placeholder=\"Go to, open, or make\u2026\" " +
			"autocomplete=\"off\" spellcheck=\"false\">" +
			"<ul class=\"palette-list\"></ul>" +
			"<div class=\"palette-hint\"><span><kbd>\u2191</kbd><kbd>\u2193</kbd> " +
			"move</span><span><kbd>Enter</kbd> open</span>" +
			"<span><kbd>Esc</kbd> close</span></div></div>";

		backdrop.addEventListener("click", function (event) {
			if (event.target === backdrop) {
				closePalette();
			}
		});

		document.body.appendChild(backdrop);

		paletteState = {
			backdrop: backdrop,
			input: backdrop.querySelector(".palette-input"),
			list: backdrop.querySelector(".palette-list"),
			items: [],
			cursor: 0,
			timer: null,
			request: 0
		};

		paletteState.input.addEventListener("input", function () {
			if (paletteState.timer) {
				window.clearTimeout(paletteState.timer);
			}

			paletteState.timer = window.setTimeout(refreshPalette, 120);
		});

		paletteState.input.addEventListener("keydown", function (event) {
			if (event.key === "ArrowDown") {
				event.preventDefault();
				setPaletteCursor(paletteState.cursor + 1);
			} else if (event.key === "ArrowUp") {
				event.preventDefault();
				setPaletteCursor(paletteState.cursor - 1);
			} else if (event.key === "Enter") {
				event.preventDefault();
				pickPalette(paletteState.items[paletteState.cursor]);
			} else if (event.key === "Escape") {
				event.preventDefault();
				closePalette();
			}
		});

		paletteState.input.focus();
		refreshPalette();
	}

	function setPaletteCursor(index) {
		if (!paletteState || !paletteState.items.length) {
			return;
		}

		var n = paletteState.items.length;

		paletteState.cursor = ((index % n) + n) % n;

		paletteState.list.querySelectorAll(".palette-item").forEach(function (el, i) {
			el.classList.toggle("active", i === paletteState.cursor);

			if (i === paletteState.cursor && el.scrollIntoView) {
				el.scrollIntoView({ block: "nearest" });
			}
		});
	}

	function pickPalette(item) {
		if (!item) {
			return;
		}

		rememberPick(item);
		closePalette();
		window.location.href = item.url;
	}

	function refreshPalette() {
		var q = paletteState.input.value.trim();
		var request = ++paletteState.request;

		/* An empty box offers what was picked recently, without a round
		 * trip; anything typed asks the server. */
		if (!q) {
			renderPalette([{ group: "Recent", items: recentPicks().map(function (r) {
				return { label: r.label, url: r.url, kind: r.kind || "" };
			}) }], "Type to find a page, a record type, or a record.");
			return;
		}

		fetch("/api/v1/palette?q=" + encodeURIComponent(q), {
			credentials: "same-origin",
			headers: { "Accept": "application/json" }
		}).then(function (response) {
			return response.ok ? response.json() : null;
		}).then(function (data) {
			if (!data || !paletteState || request !== paletteState.request) {
				return;
			}

			var groups = [];
			var pages = (data.pages || []).map(function (p) {
				return { label: p.label, url: p.url, kind: "page" };
			});
			var news = (data.types || []).map(function (t) {
				return { label: "New " + t.label.replace(/s$/, ""),
				         url: t.new_url, kind: t.type };
			});
			var lists = (data.types || []).map(function (t) {
				return { label: "All " + t.label, url: t.url, kind: t.type };
			});
			var records = (data.records || []).map(function (r) {
				return { label: r.label, url: r.url, kind: r.type };
			});

			if (records.length) { groups.push({ group: "Records", items: records }); }
			if (pages.length)   { groups.push({ group: "Pages", items: pages }); }
			if (lists.length)   { groups.push({ group: "Lists", items: lists }); }
			if (news.length)    { groups.push({ group: "Make", items: news }); }

			renderPalette(groups, "Nothing matches \u201c" + q + "\u201d.");
		}).catch(function () {
			/* The palette is a convenience; a failed lookup shows nothing. */
		});
	}

	function renderPalette(groups, emptyText) {
		var list = paletteState.list;
		var items = [];

		list.innerHTML = "";

		groups.forEach(function (group) {
			if (!group.items.length) {
				return;
			}

			var heading = document.createElement("li");

			heading.className = "palette-group";
			heading.textContent = group.group;
			list.appendChild(heading);

			group.items.forEach(function (item) {
				var el = document.createElement("li");
				var kind = document.createElement("span");

				el.className = "palette-item";
				el.textContent = item.label;
				kind.className = "palette-kind";
				kind.textContent = item.kind || "";
				el.appendChild(kind);

				el.addEventListener("mouseenter", function () {
					setPaletteCursor(items.indexOf(item));
				});
				el.addEventListener("click", function () {
					pickPalette(item);
				});

				list.appendChild(el);
				items.push(item);
			});
		});

		if (!items.length) {
			var empty = document.createElement("li");

			empty.className = "palette-empty";
			empty.textContent = emptyText;
			list.appendChild(empty);
		}

		paletteState.items = items;
		paletteState.cursor = 0;
		setPaletteCursor(0);
	}

	/* ------------------------------------------------------------------ */
	/* Lists: the keyboard cursor and bulk edits                          */
	/* ------------------------------------------------------------------ */

	/*
	 * j and k walk the rows of a list, Enter opens the one under the
	 * cursor, x ticks it. The cursor is a class on the row, so it is
	 * visible and survives a re-render of the bulk bar.
	 */
	function moveListCursor(key) {
		var table = document.querySelector("table[data-list]");

		if (!table) {
			return false;
		}

		var rows = Array.prototype.slice.call(table.querySelectorAll("tbody tr"));

		if (!rows.length) {
			return false;
		}

		var current = rows.findIndex(function (row) {
			return row.classList.contains("cursor");
		});

		if (key === "j" || key === "k") {
			var next = current < 0 ? 0 : current + (key === "j" ? 1 : -1);

			next = Math.max(0, Math.min(rows.length - 1, next));
			rows.forEach(function (row, i) {
				row.classList.toggle("cursor", i === next);
			});
			rows[next].scrollIntoView({ block: "nearest" });
			return true;
		}

		if (current < 0) {
			return false;
		}

		if (key === "Enter") {
			var href = rows[current].getAttribute("data-href");

			if (href) {
				window.location.href = href;
			}

			return true;
		}

		if (key === "x") {
			var box = rows[current].querySelector("[data-bulk-id]");

			if (box) {
				box.checked = !box.checked;
				box.dispatchEvent(new Event("change", { bubbles: true }));
			}

			return true;
		}

		return false;
	}

	/*
	 * The bulk bar appears when a row is ticked and carries the ids in
	 * a hidden field, so the form works exactly as it would with the
	 * ids typed in. Choosing an enum or boolean field swaps the value
	 * box for a select of its choices, which the option carries.
	 */
	function wireBulk() {
		var bar = document.querySelector("[data-bulk-bar]");

		if (!bar) {
			return;
		}

		var ids = bar.querySelector("[data-bulk-ids]");
		var count = bar.querySelector("[data-bulk-count]");
		var field = bar.querySelector("[data-bulk-field]");
		var slot = bar.querySelector("[data-bulk-value-slot]");
		var all = document.querySelector("[data-bulk-all]");

		function boxes() {
			return Array.prototype.slice.call(
				document.querySelectorAll("[data-bulk-id]"));
		}

		function sync() {
			var picked = boxes().filter(function (box) { return box.checked; });

			picked.forEach(function (box) {
				box.closest("tr").classList.add("selected");
			});
			boxes().filter(function (box) { return !box.checked; })
				.forEach(function (box) {
					box.closest("tr").classList.remove("selected");
				});

			ids.value = picked.map(function (box) {
				return box.getAttribute("data-bulk-id");
			}).join(",");
			count.textContent = picked.length + " selected";
			bar.hidden = picked.length === 0;

			all = document.querySelector("[data-bulk-all]");
			if (all) {
				all.checked = picked.length > 0 && picked.length === boxes().length;
			}
		}

		function valueControl() {
			var option = field.options[field.selectedIndex];
			var choices = option ? option.getAttribute("data-options") : null;

			if (choices) {
				var select = document.createElement("select");

				select.name = "value";
				select.setAttribute("data-bulk-value", "");
				choices.split(",").forEach(function (choice) {
					var opt = document.createElement("option");

					opt.value = choice;
					opt.textContent = choice;
					select.appendChild(opt);
				});
				slot.innerHTML = "";
				slot.appendChild(select);
			} else if (!slot.querySelector("input")) {
				slot.innerHTML = "<input type=\"text\" name=\"value\" " +
				                 "placeholder=\"New value\" data-bulk-value>";
			}
		}

		document.addEventListener("change", function (event) {
			if (event.target.matches("[data-bulk-id]")) {
				sync();
			}
		});

		/* Delegated, and the box looked up each time: a sort swaps the
		 * list's table, heading row and all, for a fresh one. */
		document.addEventListener("change", function (event) {
			if (event.target.matches("[data-bulk-all]")) {
				boxes().forEach(function (box) { box.checked = event.target.checked; });
				sync();
			}
		});

		field.addEventListener("change", valueControl);
		valueControl();

		bar.querySelector("[data-bulk-clear]").addEventListener("click", function () {
			boxes().forEach(function (box) { box.checked = false; });
			sync();
		});

		bar.querySelector("[data-bulk-delete]").addEventListener("click", function (event) {
			var n = ids.value ? ids.value.split(",").length : 0;

			if (!window.confirm("Delete " + n + " record" + (n === 1 ? "" : "s")
			                    + "? They can be restored.")) {
				event.preventDefault();
			}
		});

		sync();
	}

	/* ------------------------------------------------------------------ */
	/* The inbox and watching                                              */
	/* ------------------------------------------------------------------ */

	/*
	 * The count in the sidebar is polled gently, and marking one read is
	 * done in place: the row slides away and the count drops, without a
	 * reload. Both fall back to the plain form and page load.
	 */
	function wireInbox() {
		var badge = document.querySelector("[data-inbox-count]");

		function setCount(n) {
			if (!badge) {
				return;
			}

			var was = parseInt(badge.textContent, 10) || 0;

			badge.textContent = n;
			badge.classList.toggle("empty", n === 0);

			if (n > was) {
				badge.classList.remove("bump");
				void badge.offsetWidth;
				badge.classList.add("bump");
			}
		}

		if (badge) {
			window.setInterval(function () {
				if (document.hidden) {
					return;
				}

				fetch("/inbox/count", { credentials: "same-origin",
				                        headers: { "Accept": "application/json" } })
					.then(function (r) { return r.ok ? r.json() : null; })
					.then(function (data) {
						if (data && typeof data.unread === "number") {
							setCount(data.unread);
						}
					})
					.catch(function () {});
			}, 45000);
		}

		document.querySelectorAll("[data-inbox-read]").forEach(function (form) {
			form.addEventListener("submit", function (event) {
				var item = form.closest("[data-notification]");
				var data = new URLSearchParams(new FormData(form));

				event.preventDefault();
				data.set("async", "1");

				fetch(form.getAttribute("action"), {
					method: "POST",
					credentials: "same-origin",
					headers: { "Content-Type": "application/x-www-form-urlencoded" },
					body: data.toString()
				}).then(function (response) {
					if (!response.ok) {
						throw new Error("read failed");
					}

					if (item) {
						item.classList.add("leaving");
						window.setTimeout(function () {
							item.classList.remove("unread");
							item.classList.remove("leaving");
							form.remove();
						}, 350);
					}

					if (badge) {
						setCount(Math.max(0, (parseInt(badge.textContent, 10) || 0) - 1));
					}
				}).catch(function () {
					form.submit();
				});
			});
		});

		document.querySelectorAll("[data-watch]").forEach(function (form) {
			form.addEventListener("submit", function (event) {
				var data = new URLSearchParams(new FormData(form));
				var button = form.querySelector("button");
				var action = form.querySelector("[name=action]");

				event.preventDefault();
				data.set("async", "1");

				fetch(form.getAttribute("action"), {
					method: "POST",
					credentials: "same-origin",
					headers: { "Content-Type": "application/x-www-form-urlencoded" },
					body: data.toString()
				}).then(function (response) {
					if (!response.ok) {
						throw new Error("watch failed");
					}

					var watching = action.value === "watch";

					action.value = watching ? "unwatch" : "watch";
					button.classList.toggle("watching", watching);
					button.lastChild.textContent = watching ? " Watching" : " Watch";
					toast(watching ? "You will be told when this changes"
					               : "No longer watching", "positive");
				}).catch(function () {
					form.submit();
				});
			});
		});
	}

	/* ------------------------------------------------------------------ */
	/* The assistant's cards                                               */
	/* ------------------------------------------------------------------ */

	/*
	 * A summary or a drafted reply arrives as a card with two buttons:
	 * copy it, or put it in the comment composer. "Use it" fills the box
	 * and focuses it rather than posting: a reply that sent itself would
	 * be the one thing in this program that reached a customer without
	 * anybody reading it.
	 */
	function wireAssist(root) {
		(root || document).querySelectorAll("[data-assist-copy]").forEach(function (button) {
			if (button.ventureWired) {
				return;
			}

			button.ventureWired = true;
			button.addEventListener("click", function () {
				var body = button.closest(".assist-card")
					.querySelector("[data-assist-body]");

				if (!body || !navigator.clipboard) {
					return;
				}

				/* A draft that can be edited lives in a textarea, whose
				 * textContent is what it arrived as, not what it says
				 * now. */
				navigator.clipboard.writeText(
					("value" in body) ? body.value : body.textContent
				).then(function () {
					toast("Copied", "positive");
				}).catch(function () {
					toast("Could not copy that", "negative");
				});
			});
		});

		(root || document).querySelectorAll("[data-assist-use]").forEach(function (button) {
			if (button.ventureWired) {
				return;
			}

			button.ventureWired = true;
			button.addEventListener("click", function () {
				var body = button.closest(".assist-card")
					.querySelector("[data-assist-body]");
				var box = document.querySelector(
					".comment-composer textarea[name=body]");

				if (!body || !box) {
					return;
				}

				box.value = body.textContent;
				box.focus();
				box.scrollIntoView({ block: "center", behavior: "smooth" });
				toast("In the composer \u2014 read it before you send it",
				      "positive", 6000);
			});
		});
	}

	/*
	 * A pasted secret is shown once and is long; clicking it copies the
	 * whole thing, because selecting sixty-four characters by hand is
	 * how a character gets left behind.
	 */
	function wireSecrets(root) {
		(root || document).querySelectorAll("[data-copy]").forEach(function (block) {
			if (block.ventureWired) {
				return;
			}

			block.ventureWired = true;
			block.addEventListener("click", function () {
				if (!navigator.clipboard) {
					return;
				}

				navigator.clipboard.writeText(block.textContent.trim())
					.then(function () { toast("Copied", "positive"); })
					.catch(function () {});
			});
		});
	}

	/* ------------------------------------------------------------------ */
	/* Bootstrap                                                           */
	/* ------------------------------------------------------------------ */

	/* ------------------------------------------------------------------ */
	/* The dashboard widget editor                                         */
	/* ------------------------------------------------------------------ */

	/*
	 * Each kind option carries the settings its kind reads, so the form
	 * shows only those and the help for the chosen kind. Without this the
	 * whole form shows and still works; this is the difference between a
	 * form with five boxes and one with fifteen.
	 */
	function wireWidgetEditor() {
		var select = document.querySelector("select[data-widget-kind]");
		var help = document.querySelector("[data-widget-kind-help]");
		var always = ["title", "span", "position", "refresh_seconds"];

		if (!select) {
			return;
		}

		function apply() {
			var option = select.options[select.selectedIndex];
			var uses = option ? (option.getAttribute("data-uses") || "").split(" ") : [];

			document.querySelectorAll("[data-widget-field]").forEach(function (field) {
				var name = field.getAttribute("data-widget-field");

				if (name === "kind") {
					return;
				}

				field.hidden = always.indexOf(name) < 0 && uses.indexOf(name) < 0;
			});

			if (help && option) {
				help.textContent = option.textContent + ": reads "
					+ (uses.filter(Boolean).join(", ") || "nothing");
			}
		}

		select.addEventListener("change", apply);
		apply();
	}

	/* ------------------------------------------------------------------ */
	/* The dashboard grid editor                                           */
	/* ------------------------------------------------------------------ */

	/*
	 * Drag a card onto a cell; the server decides whether it fits and
	 * says so. Occupancy is computed here only to colour the cells while
	 * dragging -- green where the card's top-left could land, red where
	 * it would overlap or fall off the edge -- so the answer is never a
	 * surprise. The nudge buttons in each card need none of this.
	 */
	/*
	 * The dashboard grid, as a canvas.
	 *
	 * Cards are dragged with the pointer rather than dropped onto a
	 * target, and resized by their corner rather than by eight buttons.
	 * The first version of this used HTML5 drag-and-drop onto cells:
	 * correct, and nothing like moving something. A drag has to follow
	 * the cursor, show where the card will land before you let go, and
	 * leave the page where it was afterwards.
	 *
	 * The rules stay the server's. Every gesture ends in the same POST a
	 * nudge button sends, and the nudge buttons are still there for the
	 * keyboard and for a browser with no scripting -- this is a nicer
	 * way to reach the same endpoint, not a second implementation of
	 * placement.
	 */
	function wireGridEditor() {
		var grid = document.querySelector("[data-grid-editor]");

		if (!grid) {
			return;
		}

		var columns = parseInt(grid.dataset.gridColumns, 10) || 1;
		var slug = window.location.pathname.split("/")[2] || "";
		var MAX_ROWS = 60;
		var drag = null;
		var ghost = null;

		function cards() {
			return Array.prototype.slice.call(
				grid.querySelectorAll("[data-widget]"));
		}

		function box(card) {
			return {
				col: parseInt(card.dataset.col, 10) || 1,
				row: parseInt(card.dataset.row, 10) || 1,
				width: parseInt(card.dataset.width, 10) || 1,
				height: parseInt(card.dataset.height, 10) || 1
			};
		}

		/*
		 * Where every column and row actually is, measured from the
		 * cells the browser has already laid out.
		 *
		 * Not arithmetic from one cell's size, which is what this did
		 * first and what made a drag land in row 15 of a nine-row page:
		 * the rows are minmax(150px, auto), so a row holding a list is
		 * half as tall again as one holding a count, and multiplying a
		 * pointer offset by "the" row height is multiplying by a number
		 * that does not exist. The cells are laid out by the same grid
		 * as the cards, so their boxes are the answer rather than an
		 * estimate of it.
		 */
		function geometry() {
			var cells = Array.prototype.slice.call(
				grid.querySelectorAll("[data-cell]"));
			var cols = [];
			var rows = [];

			cells.forEach(function (cell) {
				var col = parseInt(cell.dataset.col, 10);
				var row = parseInt(cell.dataset.row, 10);
				var rect = cell.getBoundingClientRect();

				if (rect.width < 1 || rect.height < 1) {
					return;
				}

				if (row === 1) {
					cols[col] = { start: rect.left, end: rect.right };
				}

				if (col === 1) {
					rows[row] = { start: rect.top, end: rect.bottom };
				}
			});

			/*
			 * No measurable cell means the grid is not a grid right
			 * now: under 900px every card collapses to one column and
			 * the cells are hidden, so there is nowhere meaningful to
			 * drop and no drag to start.
			 */
			if (!cols.length || !rows.length) {
				return null;
			}

			return { cols: cols, rows: rows };
		}

		/*
		 * Which column or row a coordinate falls in. Past either end it
		 * clamps, so dragging off the edge pins to the edge rather than
		 * doing nothing.
		 */
		function slotAt(track, position) {
			var first = 0;
			var last = 0;
			var i;

			for (i = 1; i < track.length; i++) {
				if (!track[i]) {
					continue;
				}

				if (!first) {
					first = i;
				}

				last = i;

				if (position < track[i].end) {
					return Math.max(i, first);
				}
			}

			return last || 1;
		}

		function clamp(value, low, high) {
			return Math.max(low, Math.min(high, value));
		}

		/* Which card, if any, sits under a rectangle. */
		function occupants(area, except) {
			return cards().filter(function (card) {
				var other = box(card);

				if (card === except) {
					return false;
				}

				return area.col < other.col + other.width
					&& other.col < area.col + area.width
					&& area.row < other.row + other.height
					&& other.row < area.row + area.height;
			});
		}

		function fits(area) {
			return area.col >= 1 && area.row >= 1 && area.width >= 1
				&& area.height >= 1
				&& area.col + area.width - 1 <= columns
				&& area.row + area.height - 1 <= MAX_ROWS;
		}

		/*
		 * The landing rectangle. Green where the card will go, amber
		 * where it will trade places with the card already there, red
		 * where it cannot go at all.
		 */
		function showGhost(area, state) {
			if (!ghost) {
				ghost = document.createElement("div");
				ghost.className = "grid-ghost";
				grid.appendChild(ghost);
			}

			ghost.style.gridColumn = area.col + " / span " + area.width;
			ghost.style.gridRow = area.row + " / span " + area.height;
			ghost.className = "grid-ghost " + state;
		}

		function hideGhost() {
			if (ghost) {
				ghost.remove();
				ghost = null;
			}
		}

		function setCard(card, area) {
			card.style.gridColumn = area.col + " / span " + area.width;
			card.style.gridRow = area.row + " / span " + area.height;
			card.dataset.col = String(area.col);
			card.dataset.row = String(area.row);
			card.dataset.width = String(area.width);
			card.dataset.height = String(area.height);

			var where = card.querySelector(".widget-where");

			if (where) {
				where.textContent = area.col + "," + area.row + " · "
					+ area.width + "×" + area.height;
			}
		}

		/* Every gesture lands here: one POST, the server's answer wins. */
		function send(card, path, data, area, before) {
			data.set("async", "1");

			fetch("/dashboards/" + encodeURIComponent(slug) + "/widgets/"
				+ card.dataset.widget + "/" + path, {
				method: "POST",
				headers: { "Content-Type": "application/x-www-form-urlencoded" },
				body: data.toString(),
				credentials: "same-origin"
			}).then(function (response) {
				if (response.ok) {
					return null;
				}

				return response.json().then(function (body) {
					throw new Error((body && body.error && body.error.message)
						|| "That move was refused");
				});
			}).then(function () {
				card.classList.add("settled");
				window.setTimeout(function () {
					card.classList.remove("settled");
				}, 400);
			}).catch(function (problem) {
				/* Put it back where it was and say why. The card the
				 * pointer moved is wrong now, and leaving it wrong is
				 * worse than a jump. */
				setCard(card, before);

				if (area && area.partner) {
					setCard(area.partner.card, area.partner.before);
				}

				toast(problem.message, "negative", 6000);
			});
		}

		function begin(event, card, mode) {
			var g = geometry();
			var rect;

			/* Nothing to measure: the grid has collapsed to one column,
			 * where a position on it means nothing. */
			if (!g) {
				return;
			}

			rect = card.getBoundingClientRect();

			drag = {
				card: card,
				mode: mode,
				geometry: g,
				before: box(card),
				startX: event.clientX,
				startY: event.clientY,
				originLeft: rect.left,
				originTop: rect.top,
				area: box(card),
				state: "free",
				moved: false
			};

			card.classList.add(mode === "resize" ? "resizing" : "lifting");
			grid.classList.add("busy");

			/*
			 * Capture keeps the drag alive when the pointer leaves the
			 * card, which it does immediately. It throws for a pointer
			 * the browser does not consider active; the drag still
			 * works without it as long as the pointer stays over the
			 * grid, so a failure here is not worth abandoning for.
			 */
			try {
				card.setPointerCapture(event.pointerId);
			} catch (e) {
				/* Carry on uncaptured. */
			}

			event.preventDefault();
		}

		function update(event) {
			if (!drag) {
				return;
			}

			var g = drag.geometry;
			var area;

			if (Math.abs(event.clientX - drag.startX) > 2
			    || Math.abs(event.clientY - drag.startY) > 2) {
				drag.moved = true;
			}

			if (drag.mode === "move") {
				/*
				 * The card follows the pointer with a transform, which
				 * neither reflows the grid nor fights the placement
				 * already in its style. Where it will land is worked
				 * out from its own top-left corner, not the cursor, so
				 * grabbing a card by its middle does not shift it.
				 */
				var dx = event.clientX - drag.startX;
				var dy = event.clientY - drag.startY;

				drag.card.style.transform = "translate(" + dx + "px," + dy + "px)";

				/*
				 * Measured from the card's own top-left corner plus a
				 * few pixels, not from the cursor: grabbing a card by
				 * its middle and having it jump so the cursor is its
				 * corner is the thing that makes a drag feel wrong.
				 */
				area = {
					col: clamp(slotAt(g.cols, drag.originLeft + dx + 4), 1,
						columns - drag.before.width + 1),
					row: clamp(slotAt(g.rows, drag.originTop + dy + 4), 1,
						MAX_ROWS - drag.before.height + 1),
					width: drag.before.width,
					height: drag.before.height
				};
			} else {
				/*
				 * Resizing changes the card's own span as you drag. That
				 * is safe here and nowhere else: every card on an
				 * editable grid carries an explicit placement, so
				 * nothing reflows around the one that is growing.
				 */
				/* The corner is dragged to the cell the card should end
				 * at, so the size is that cell minus where it starts. */
				area = {
					col: drag.before.col,
					row: drag.before.row,
					width: clamp(slotAt(g.cols, event.clientX)
						- drag.before.col + 1, 1,
						columns - drag.before.col + 1),
					height: clamp(slotAt(g.rows, event.clientY)
						- drag.before.row + 1, 1, 8)
				};

				setCard(drag.card, area);
			}

			var taken = fits(area) ? occupants(area, drag.card) : [];

			if (!fits(area)) {
				drag.state = "refused";
			} else if (taken.length === 0) {
				drag.state = "free";
			} else if (drag.mode === "move" && taken.length === 1
			           && box(taken[0]).width === area.width
			           && box(taken[0]).height === area.height) {
				drag.state = "swap";
				drag.partner = taken[0];
			} else {
				drag.state = "refused";
			}

			if (drag.state !== "swap") {
				drag.partner = null;
			}

			drag.area = area;
			showGhost(area, drag.state);
		}

		function finish(cancelled) {
			if (!drag) {
				return;
			}

			var card = drag.card;
			var mode = drag.mode;
			var area = drag.area;
			var before = drag.before;
			var state = drag.state;
			var partner = drag.partner;
			var moved = drag.moved;

			card.classList.remove("lifting", "resizing");
			grid.classList.remove("busy");
			card.style.transform = "";
			hideGhost();
			drag = null;

			if (cancelled || !moved) {
				setCard(card, before);
				return;
			}

			if (state === "refused") {
				setCard(card, before);
				toast(mode === "resize"
					? "It will not fit at that size."
					: "Something else is there, and they are not the same "
					  + "size to trade.", "negative");
				return;
			}

			if (state === "swap" && partner) {
				var partnerBefore = box(partner);
				var swap = new URLSearchParams();

				setCard(card, partnerBefore);
				setCard(partner, before);
				swap.set("with", partner.dataset.widget);
				send(card, "swap", swap, {
					partner: { card: partner, before: partnerBefore }
				}, before);
				return;
			}

			var data = new URLSearchParams();

			setCard(card, area);
			data.set("col", String(area.col));
			data.set("row", String(area.row));
			data.set("width", String(area.width));
			data.set("height", String(area.height));
			send(card, "place", data, null, before);
		}

		grid.addEventListener("pointerdown", function (event) {
			var card = event.target.closest("[data-widget]");

			if (!card || event.button !== 0 || drag) {
				return;
			}

			if (event.target.closest("[data-resize]")) {
				begin(event, card, "resize");
				return;
			}

			/* Anything you could click is not a handle. */
			if (event.target.closest("a, button, input, select, textarea, "
			                         + "label")) {
				return;
			}

			begin(event, card, "move");
		});

		grid.addEventListener("pointermove", update);

		grid.addEventListener("pointerup", function () {
			finish(false);
		});

		grid.addEventListener("pointercancel", function () {
			finish(true);
		});

		document.addEventListener("keydown", function (event) {
			if (drag && event.key === "Escape") {
				event.preventDefault();
				finish(true);
			}
		});
	}

	/* A normal browser navigation can take time before the next page paints.
	 * Acknowledge it now and suppress repeated clicks on that destination. */
	function wireNavigationFeedback() {
		var pending = null;
		var timer;

		function clear() {
			if (pending) {
				pending.link.classList.remove("navigation-pending");
				if (pending.busy === null) pending.link.removeAttribute("aria-busy");
				else pending.link.setAttribute("aria-busy", pending.busy);
				pending = null;
			}
			document.body.classList.remove("navigation-pending");
			window.clearTimeout(timer);
		}

		document.addEventListener("click", function (event) {
			if (event.defaultPrevented || event.button !== 0 || event.ctrlKey ||
			    event.metaKey || event.shiftKey || event.altKey) return;
			var link = event.target.closest && event.target.closest("a[href]");
			if (!link || link.hasAttribute("download") ||
			    (link.getAttribute("target") && link.getAttribute("target") !== "_self") ||
			    link.hasAttribute("hx-get") || link.hasAttribute("hx-post") ||
			    link.closest("[hx-boost='true']")) return;
			var href = link.getAttribute("href");
			if (!href || href.charAt(0) === "#") return;
			var destination;
			try { destination = new URL(href, window.location.href); }
			catch (ignore) { return; }
			if (destination.origin !== window.location.origin ||
			    (destination.protocol !== "https:" && destination.protocol !== "http:")) return;
			var current = new URL(window.location.href);
			if (destination.hash && destination.pathname === current.pathname &&
			    destination.search === current.search) return;
			if (pending && pending.href === destination.href) {
				event.preventDefault();
				return;
			}
			clear();
			pending = {link: link, href: destination.href, busy: link.getAttribute("aria-busy")};
			link.setAttribute("aria-busy", "true");
			link.classList.add("navigation-pending");
			document.body.classList.add("navigation-pending");
			/* A cancelled download or navigation must never strand a link. */
			timer = window.setTimeout(clear, 15000);
		});
		window.addEventListener("pageshow", clear);
		document.addEventListener("keydown", function (event) {
			if (event.key === "Escape") clear();
		});
	}

	function init() {
		applyTheme(storedTheme());

		document.querySelectorAll("[data-theme-toggle]").forEach(function (el) {
			el.addEventListener("click", cycleTheme);
		});

		document.querySelectorAll("[data-theme-option]").forEach(function (el) {
			el.addEventListener("click", function () {
				setTheme(el.getAttribute("data-theme-option"));
			});
		});

		document.querySelectorAll("[data-ai-toggle]").forEach(function (el) {
			el.addEventListener("click", togglePanel);
		});

		document.querySelectorAll("[data-ai-close]").forEach(function (el) {
			el.addEventListener("click", function () {
				setPanelOpen(false);
			});
		});

		document.querySelectorAll("[data-ai-new]").forEach(function (el) {
			el.addEventListener("click", startNewThread);
		});

		document.querySelectorAll("[data-ai-export]").forEach(function (el) {
			el.addEventListener("click", exportThread);
		});

		document.querySelectorAll("[data-ai-starter]").forEach(function (el) {
			el.addEventListener("click", function () {
				askQuestion(el.textContent);
			});
		});

		wireChatLogClicks();
		syncStarters();

		try {
			var stored = window.localStorage.getItem(STORAGE_PANEL);

			if (stored === "1") {
				setPanelOpen(true);
			} else if (stored === "0" && panel()
			           && panel().classList.contains("open")) {
				/* The server rendered it open (ui.chat_dock_expanded)
				 * but this browser last chose to close it. */
				setPanelOpen(false);
			} else if (panel() && panel().classList.contains("open")) {
				/* Rendered open with no stored preference: make the
				 * body class agree so the launcher hides. */
				document.body.classList.add("ai-open");
			}
		} catch (e) {
			/* No stored preference; leave the panel as rendered. */
		}

		resumeThread();
		wireComposer();
		wirePanelResize();
		wireAttachments();
		wirePodEditor();
		wireReplyTools(document);
		wireChatStream(document);
		wireSameParent(document);
		/* Capture phase, so a comment form is posted in place before the
		 * page's inline-form handler sees it. */
		document.addEventListener("submit", discussion_submit, true);
		wire_discussion(document);
		wireInlineForms();
		wireNavigationFeedback();
		wirePickers(document);
		wireRecordPickers(document);
		wireHarness(document);
		wireProviderFields(document);
		wireQueryBars(document);

		document.addEventListener("mousedown", function (event) {
			if (openPicker && !openPicker.wrap.contains(event.target)) {
				closePicker();
			}
		});

	/*
	 * The kanban board.
	 *
	 * Every card also carries a status select and a Move button, which is
	 * what a browser without scripting uses -- and what this handler posts
	 * to. There is one endpoint and one set of rules; dragging is a nicer
	 * way to reach them, not a second implementation that can disagree.
	 *
	 * Move and Assign post from here and redraw only their own card: the
	 * page is never reloaded, so the filters, the scroll position and a
	 * picker open on another card all stay as they were. The new card is
	 * taken from this same page asked for again, so the server stays the
	 * only thing that draws a card and the only judge of the filters.
	 */

	/* While its write is out a card takes no clicks, keys or drags. */
	function board_set_busy(card, busy) {
		card.inert = busy;

		if (busy) {
			card.setAttribute("aria-busy", "true");
		} else {
			card.removeAttribute("aria-busy");
		}
	}

	/* Resolves when the write is saved; rejects with the words to show. */
	function board_post(action, data) {
		data.set("async", "1");

		return fetch(action, {
			method: "POST",
			mode: "same-origin",
			credentials: "same-origin",
			body: data,
			headers: { "Accept": "text/html", "X-Venture-Inline": "1" }
		}).catch(function () {
			/* The write may have committed before its reply was lost. */
			throw new Error(failureMessage(""));
		}).then(function (response) {
			/* A saved write answers JSON. A redirect is the sign-in page. */
			if (response.redirected) {
				window.location.assign(response.url);
				throw new Error("Please sign in again. Nothing was changed.");
			}

			if (!response.ok) {
				return response.text().then(function (text) {
					throw new Error(failureMessage(text));
				});
			}

			return null;
		});
	}

	/*
	 * Puts @card where, and as, the server now draws it. A card the page's
	 * filters no longer match is taken off the board, as a reload would.
	 * @action is the form that was pressed, whose button gets focus back.
	 */
	function board_redraw(board, card, action) {
		var read = (board.board_reads || 0) + 1;

		board.board_reads = read;

		return fetch(window.location.href, {
			credentials: "same-origin",
			cache: "no-store",
			headers: { "Accept": "text/html" }
		}).then(function (response) {
			if (!response.ok) {
				throw new Error("board not read");
			}

			return response.text();
		}).then(function (html) {
			var page = new DOMParser().parseFromString(html, "text/html");
			var fresh_board = page.querySelector("[data-board]");
			var id = card.dataset.ticket;
			var selector = "[data-ticket=\"" + id + "\"]";
			var active = document.activeElement;
			var refocus = !active || active === document.body
				|| card.contains(active);
			var fresh;
			var column;
			var next;
			var replacement;
			var summary;
			var fresh_summary;
			var button;

			if (!fresh_board) {
				throw new Error("board not read");
			}

			/* The heading's totals; an older answer never undoes a newer. */
			summary = document.querySelector(".page-title .subtitle");
			fresh_summary = page.querySelector(".page-title .subtitle");

			if (read === board.board_reads && summary && fresh_summary) {
				summary.innerHTML = fresh_summary.innerHTML;
			}

			fresh = fresh_board.querySelector(selector);
			column = fresh ? board.querySelector("[data-drop=\""
				+ fresh.closest("[data-drop]").dataset.drop + "\"]") : null;

			if (!column) {
				card.remove();
				updateColumnCounts(board);
				toast("Ticket #" + id + " was saved. It no longer matches this view.");
				return;
			}

			/* Before the first card after it that is on this board too. */
			next = fresh.nextElementSibling;
			while (next && !column.querySelector("[data-ticket=\""
			                                     + next.dataset.ticket + "\"]")) {
				next = next.nextElementSibling;
			}
			next = next ? column.querySelector("[data-ticket=\""
				+ next.dataset.ticket + "\"]") : null;

			replacement = document.importNode(fresh, true);
			card.remove();
			column.insertBefore(replacement, next);
			wirePickers(replacement);
			updateColumnCounts(board);

			button = action ? replacement.querySelector("form[action=\""
				+ action + "\"] button[type=submit]") : null;

			if (button && refocus) {
				button.focus({ preventScroll: true });
			}
		});
	}

	/* A card's own Move or Assign, ahead of the page's inline-form handler,
	 * which would follow the redirect and load the whole board again. */
	function board_submit(board, event) {
		var form = event.target;
		var card = form.closest("[data-ticket]");
		var action = form.getAttribute("action");

		if (!card || !window.fetch) {
			return;
		}

		event.preventDefault();

		if (card.inert) {
			return;
		}

		board_set_busy(card, true);

		board_post(action, new URLSearchParams(new FormData(form))).then(function () {
			return board_redraw(board, card, action).catch(function () {
				board_set_busy(card, false);
				toast("Ticket #" + card.dataset.ticket + " was saved, but the board "
					+ "could not be read again. Reload to see it.", "warning", 7000);
			});
		}, function (error) {
			board_set_busy(card, false);
			markInvalidField(form, error.message);
			toast(error.message, "negative", 7000);
		});
	}

	function wireBoard(root) {
		var board = root.querySelector("[data-board]");

		if (!board) {
			return;
		}

		var dragging = null;

		board.addEventListener("submit", function (event) {
			board_submit(board, event);
		});

		board.addEventListener("dragstart", function (event) {
			var card = event.target.closest("[data-ticket]");

			if (!card) {
				return;
			}

			dragging = card;
			card.classList.add("dragging");
			event.dataTransfer.effectAllowed = "move";
			/* Firefox will not start a drag without payload. */
			event.dataTransfer.setData("text/plain", card.dataset.ticket);
		});

		board.addEventListener("dragend", function () {
			if (dragging) {
				dragging.classList.remove("dragging");
			}

			dragging = null;

			Array.prototype.forEach.call(
				board.querySelectorAll(".drop-target"),
				function (el) { el.classList.remove("drop-target"); }
			);
		});

		board.addEventListener("dragover", function (event) {
			var column = event.target.closest("[data-drop]");

			if (!column || !dragging) {
				return;
			}

			/* Without this the browser refuses the drop. */
			event.preventDefault();
			event.dataTransfer.dropEffect = "move";
			column.classList.add("drop-target");
		});

		board.addEventListener("dragleave", function (event) {
			var column = event.target.closest("[data-drop]");

			if (column && !column.contains(event.relatedTarget)) {
				column.classList.remove("drop-target");
			}
		});

		board.addEventListener("drop", function (event) {
			var column = event.target.closest("[data-drop]");

			if (!column || !dragging) {
				return;
			}

			event.preventDefault();
			column.classList.remove("drop-target");

			var card = dragging;
			var below = event.target.closest("[data-ticket]");
			var body = column;

			/*
			 * Move the card immediately, then tell the server. Waiting
			 * for a round trip to redraw a card the pointer already
			 * dropped feels broken even when it is fast.
			 */
			if (below && below !== card) {
				body.insertBefore(card, below.nextSibling);
			} else {
				body.appendChild(card);
			}

			var previous = card.previousElementSibling;
			var data = new URLSearchParams();

			data.set("status", column.dataset.drop);

			if (previous && previous.dataset.ticket) {
				data.set("after", previous.dataset.ticket);
			} else {
				data.set("first", "1");
			}

			/* Keep the fallback select in step, so the card still says
			 * the right thing if scripting is later disabled. */
			var select = card.querySelector(".ticket-move select");

			if (select) {
				select.value = column.dataset.drop;
			}

			updateColumnCounts(board);

			board_set_busy(card, true);

			board_post("/tickets/" + card.dataset.ticket + "/move", data).then(function () {
				board_set_busy(card, false);
			}, function (error) {
				/*
				 * The card is already where the pointer left it, and the
				 * server disagrees. Say so, and put it back where the
				 * server has it, rather than show a board that is wrong.
				 */
				toast(error.message, "negative", 7000);

				return board_redraw(board, card, null).catch(function () {
					board_set_busy(card, false);
					toast("The board could not be read again. Reload to see "
						+ "where the ticket is.", "warning", 7000);
				});
			});
		});
	}

	/* ------------------------------------------------------------------ */
	/* The discussion on every record                                      */
	/* ------------------------------------------------------------------ */

	/*
	 * A comment is an ordinary form that works with scripting off; all of
	 * this is enhancement: Write and Preview tabs (the preview is the
	 * server's own renderer, so it is what posting shows), a toolbar and
	 * its shortcuts, a box that grows as it is typed into, an @ menu of the
	 * people who may read the record, and posting in place -- the server
	 * answers X-Venture-Discussion with the panel drawn again, which is
	 * swapped in whole so there is one renderer.
	 *
	 * Hooks are data attributes, never class names: this script is inlined
	 * into every page, and a class name a test looks for would be found in
	 * here instead. Identifiers are snake_case, as the house style asks of
	 * new code.
	 */

	var discussion_people = {};

	function discussion_section(node) {
		return node && node.closest ? node.closest("[data-discussion]") : null;
	}

	function discussion_subject(node) {
		var section = discussion_section(node);

		if (!section) {
			return null;
		}

		return {
			type: section.getAttribute("data-subject-type"),
			id: section.getAttribute("data-subject-id")
		};
	}

	function discussion_autogrow(textarea) {
		textarea.style.height = "auto";
		textarea.style.height = Math.min(textarea.scrollHeight + 2,
			Math.round(window.innerHeight * 0.6)) + "px";
	}

	function discussion_changed(textarea) {
		discussion_autogrow(textarea);
		textarea.dispatchEvent(new Event("input", { bubbles: true }));
	}

	/* Wraps the selection, or a placeholder selected for typing over. */
	function discussion_wrap(textarea, before, after, placeholder) {
		var start = textarea.selectionStart;
		var end = textarea.selectionEnd;
		var value = textarea.value;
		var selected = value.slice(start, end) || placeholder;

		textarea.value = value.slice(0, start) + before + selected + after
			+ value.slice(end);
		textarea.focus();
		textarea.setSelectionRange(start + before.length,
			start + before.length + selected.length);
		discussion_changed(textarea);
	}

	/* Puts a mark at the start of every line the selection touches. */
	function discussion_prefix(textarea, mark) {
		var start = textarea.selectionStart;
		var end = textarea.selectionEnd;
		var value = textarea.value;
		var line_start = value.lastIndexOf("\n", start - 1) + 1;
		var block = value.slice(line_start, end);
		var marked = block.split("\n").map(function (line) {
			return line.indexOf(mark) === 0 ? line : mark + line;
		}).join("\n");

		textarea.value = value.slice(0, line_start) + marked + value.slice(end);
		textarea.focus();
		textarea.setSelectionRange(line_start + marked.length,
			line_start + marked.length);
		discussion_changed(textarea);
	}

	function discussion_format(textarea, kind) {
		var start = textarea.selectionStart;
		var end = textarea.selectionEnd;
		var value = textarea.value;
		var text;
		var insert;

		switch (kind) {
		case "bold":
			discussion_wrap(textarea, "**", "**", "bold text");
			break;
		case "italic":
			discussion_wrap(textarea, "_", "_", "emphasis");
			break;
		case "code":
			if (value.slice(start, end).indexOf("\n") >= 0) {
				discussion_wrap(textarea, "```\n", "\n```", "");
			} else {
				discussion_wrap(textarea, "`", "`", "code");
			}
			break;
		case "link":
			/* The address is what is left to type, so it is selected. */
			text = value.slice(start, end) || "text";
			insert = "[" + text + "](https://)";
			textarea.value = value.slice(0, start) + insert + value.slice(end);
			textarea.focus();
			textarea.setSelectionRange(start + text.length + 3,
				start + insert.length - 1);
			discussion_changed(textarea);
			break;
		case "list":
			discussion_prefix(textarea, "- ");
			break;
		case "quote":
			discussion_prefix(textarea, "> ");
			break;
		case "mention":
			insert = (start > 0 && !/\s/.test(value.charAt(start - 1))) ? " @" : "@";
			textarea.value = value.slice(0, start) + insert + value.slice(end);
			textarea.focus();
			textarea.setSelectionRange(start + insert.length, start + insert.length);
			discussion_changed(textarea);
			discussion_complete(textarea);
			break;
		default:
			break;
		}
	}

	/* --- The @ menu --- */

	/* "@pre" just before the caret, by the same rule the server reads a
	 * mention with: an @ inside a word or an address names nobody. */
	function discussion_mention_query(textarea) {
		var before = textarea.value.slice(0, textarea.selectionStart);
		var match = /(^|[^A-Za-z0-9.])@([A-Za-z0-9_.-]{0,32})$/.exec(before);

		if (!match || textarea.selectionStart !== textarea.selectionEnd) {
			return null;
		}

		return {
			prefix: match[2],
			start: textarea.selectionStart - match[2].length - 1
		};
	}

	function discussion_menu(textarea) {
		return textarea.form ? textarea.form.querySelector("[data-discussion-menu]") : null;
	}

	function discussion_close_menu(textarea) {
		var menu = discussion_menu(textarea);

		if (menu) {
			menu.hidden = true;
			menu.textContent = "";
		}

		textarea.setAttribute("aria-expanded", "false");
		textarea.removeAttribute("aria-activedescendant");
	}

	function discussion_menu_open(textarea) {
		var menu = discussion_menu(textarea);

		return !!(menu && !menu.hidden && menu.firstChild);
	}

	function discussion_pick(textarea, username) {
		var query = discussion_mention_query(textarea);
		var value = textarea.value;
		var insert = "@" + username + " ";
		var caret;

		if (!query) {
			return;
		}

		textarea.value = value.slice(0, query.start) + insert
			+ value.slice(textarea.selectionStart);
		caret = query.start + insert.length;
		textarea.focus();
		textarea.setSelectionRange(caret, caret);
		discussion_close_menu(textarea);
		discussion_autogrow(textarea);
	}

	function discussion_move(textarea, delta) {
		var menu = discussion_menu(textarea);
		var options = menu.querySelectorAll("[data-discussion-option]");
		var current = 0;
		var next;

		options.forEach(function (option, i) {
			if (option.getAttribute("aria-selected") === "true") {
				current = i;
			}
		});

		next = (current + delta + options.length) % options.length;
		options.forEach(function (option, i) {
			option.setAttribute("aria-selected", i === next ? "true" : "false");
		});
		textarea.setAttribute("aria-activedescendant", options[next].id);
	}

	function discussion_render_people(textarea, people) {
		var menu = discussion_menu(textarea);

		if (!menu) {
			return;
		}

		menu.textContent = "";

		if (!people.length) {
			discussion_close_menu(textarea);
			return;
		}

		people.forEach(function (person, i) {
			var option = document.createElement("div");
			var initials = document.createElement("span");
			var name = document.createElement("span");
			var handle = document.createElement("span");

			option.id = textarea.id + "-person-" + i;
			option.setAttribute("role", "option");
			option.setAttribute("data-discussion-option", person.username);
			option.setAttribute("aria-selected", i === 0 ? "true" : "false");
			initials.setAttribute("data-discussion-option-initials", "");
			initials.setAttribute("aria-hidden", "true");

			/* Their picture when the server offered one (it does only
			 * when this reader may see it), else their initials. */
			if (person.avatar_url) {
				var picture = document.createElement("img");

				picture.className = "avatar";
				picture.src = person.avatar_url;
				picture.alt = "";
				picture.width = 32;
				picture.height = 32;
				initials.appendChild(picture);
			} else {
				initials.textContent = person.initials || "?";
			}
			name.textContent = person.name || person.username;
			handle.setAttribute("data-discussion-option-handle", "");
			handle.textContent = "@" + person.username;
			option.appendChild(initials);
			option.appendChild(name);
			option.appendChild(handle);

			/* mousedown, not click: the textarea must not lose the
			 * caret it is about to have a name typed at. */
			option.addEventListener("mousedown", function (event) {
				event.preventDefault();
				discussion_pick(textarea, person.username);
			});
			menu.appendChild(option);
		});

		menu.hidden = false;
		textarea.setAttribute("aria-expanded", "true");
		textarea.setAttribute("aria-activedescendant", textarea.id + "-person-0");
	}

	function discussion_complete(textarea) {
		var query = discussion_mention_query(textarea);
		var subject = discussion_subject(textarea);
		var key;

		if (!query || !subject) {
			discussion_close_menu(textarea);
			return;
		}

		key = subject.type + "/" + subject.id + "/" + query.prefix.toLowerCase();

		if (discussion_people[key]) {
			discussion_render_people(textarea, discussion_people[key]);
			return;
		}

		window.clearTimeout(textarea.discussion_timer);
		textarea.discussion_timer = window.setTimeout(function () {
			fetch("/api/v1/comments/mentions?subject_type="
				+ encodeURIComponent(subject.type) + "&subject_id="
				+ encodeURIComponent(subject.id) + "&q="
				+ encodeURIComponent(query.prefix), {
				credentials: "same-origin",
				headers: { "Accept": "application/json" }
			}).then(function (response) {
				return response.ok ? response.json() : { users: [] };
			}).then(function (body) {
				var still = discussion_mention_query(textarea);

				discussion_people[key] = body.users || [];

				/* Only if the caret is still at the same @. */
				if (still && still.prefix.toLowerCase() === query.prefix.toLowerCase()) {
					discussion_render_people(textarea, discussion_people[key]);
				}
			}).catch(function () {
				discussion_close_menu(textarea);
			});
		}, 120);
	}

	/* --- Write and Preview --- */

	function discussion_show(form, tab) {
		var textarea = form.querySelector("[data-discussion-input]");
		var preview = form.querySelector("[data-discussion-preview]");
		var tools = form.querySelector("[data-discussion-tools]");
		var subject = discussion_subject(form);
		var empty;

		form.querySelectorAll("[data-discussion-tab]").forEach(function (button) {
			button.setAttribute("aria-selected",
				button.getAttribute("data-discussion-tab") === tab ? "true" : "false");
		});

		if (tab !== "preview") {
			preview.hidden = true;
			textarea.hidden = false;

			if (tools) {
				tools.hidden = false;
			}

			textarea.focus();
			return;
		}

		discussion_close_menu(textarea);
		preview.style.minHeight = textarea.offsetHeight + "px";
		textarea.hidden = true;
		preview.hidden = false;

		if (tools) {
			tools.hidden = true;
		}

		if (!textarea.value.trim()) {
			preview.textContent = "";
			empty = document.createElement("p");
			empty.setAttribute("data-discussion-empty-preview", "");
			empty.textContent = "Nothing to preview yet.";
			preview.appendChild(empty);
			return;
		}

		preview.textContent = "Rendering…";

		fetch("/api/v1/comments/preview", {
			method: "POST",
			credentials: "same-origin",
			headers: { "Content-Type": "application/json", "Accept": "application/json" },
			body: JSON.stringify({
				subject_type: subject ? subject.type : "",
				subject_id: subject ? Number(subject.id) : 0,
				body: textarea.value
			})
		}).then(function (response) {
			if (!response.ok) {
				return response.text().then(function (text) {
					throw new Error(failureMessage(text));
				});
			}

			return response.json();
		}).then(function (body) {
			/* The server's renderer escaped everything first; this is
			 * the same HTML posting would put on the page. */
			preview.innerHTML = body.html;
		}).catch(function (failure) {
			preview.textContent = failure.message;
		});
	}

	/* --- Posting in place --- */

	function discussion_replace(section, html, landed) {
		var holder = document.createElement("div");
		var fresh;
		var target;

		holder.innerHTML = html;
		fresh = holder.querySelector("[data-discussion]");

		if (!fresh) {
			window.location.reload();
			return;
		}

		section.parentNode.replaceChild(fresh, section);
		wire_discussion(fresh);

		target = landed ? document.getElementById("comment-" + landed) : null;

		if (target) {
			if (window.history && window.history.replaceState) {
				window.history.replaceState(null, "", "#comment-" + landed);
			}

			target.setAttribute("data-discussion-landed", "");
			target.scrollIntoView({ block: "center" });
			window.setTimeout(function () {
				target.removeAttribute("data-discussion-landed");
			}, 2600);
		}
	}

	function discussion_submit(event) {
		var form = event.target;
		var is_delete;
		var section;
		var buttons;

		if (!(form instanceof HTMLFormElement) || !window.fetch) {
			return;
		}

		is_delete = form.hasAttribute("data-discussion-delete");

		if (!is_delete && !form.hasAttribute("data-discussion-form")) {
			return;
		}

		section = discussion_section(form);

		if (!section) {
			return;
		}

		/* Ahead of the page's inline-form handler, which would follow
		 * the redirect and lose the anchor. */
		event.preventDefault();
		event.stopImmediatePropagation();

		if (form.discussion_busy) {
			return;
		}

		if (is_delete && !window.confirm("Delete this comment? Any replies to it stay in the thread.")) {
			return;
		}

		form.discussion_busy = true;
		buttons = form.querySelectorAll("button[type=submit]");
		buttons.forEach(function (button) { button.disabled = true; });

		fetch(form.getAttribute("action"), {
			method: "POST",
			mode: "same-origin",
			credentials: "same-origin",
			body: new URLSearchParams(new FormData(form)),
			headers: {
				"Accept": "text/html",
				"X-Venture-Inline": "1",
				"X-Venture-Discussion": "1"
			}
		}).then(function (response) {
			if (!response.ok) {
				return response.text().then(function (text) {
					form.discussion_busy = false;
					buttons.forEach(function (button) { button.disabled = false; });
					showFormError(form, failureMessage(text));
				});
			}

			return response.text().then(function (html) {
				discussion_replace(section, html,
					response.headers.get("X-Venture-Comment"));
			});
		}).catch(function () {
			form.discussion_busy = false;
			buttons.forEach(function (button) { button.disabled = false; });
			/* The comment may have been saved before the reply was lost. */
			showFormError(form, "The result could not be confirmed. "
				+ "Check the discussion before trying again.");
		});
	}

	/* --- Keys --- */

	function discussion_keydown(event) {
		var textarea = event.target;
		var form = textarea.form;
		var command = event.ctrlKey || event.metaKey;
		var selected;

		if (discussion_menu_open(textarea)) {
			if (event.key === "ArrowDown" || event.key === "ArrowUp") {
				event.preventDefault();
				discussion_move(textarea, event.key === "ArrowDown" ? 1 : -1);
				return;
			}

			if (event.key === "Enter" || event.key === "Tab") {
				selected = discussion_menu(textarea)
					.querySelector("[data-discussion-option][aria-selected=\"true\"]");

				if (selected) {
					event.preventDefault();
					discussion_pick(textarea,
						selected.getAttribute("data-discussion-option"));
					return;
				}
			}

			if (event.key === "Escape") {
				/* Closes the menu, and only the menu. */
				event.preventDefault();
				event.stopPropagation();
				discussion_close_menu(textarea);
				return;
			}
		}

		if (command && event.key === "Enter") {
			event.preventDefault();
			if (form.requestSubmit) {
				form.requestSubmit();
			} else {
				form.submit();
			}
			return;
		}

		if (command && !event.shiftKey && !event.altKey) {
			var shortcuts = { b: "bold", i: "italic", k: "link", e: "code" };
			var kind = shortcuts[event.key.toLowerCase()];

			if (kind) {
				/* Ctrl+K is the palette everywhere else; in a comment
				 * box it is a link, as in every editor. */
				event.preventDefault();
				event.stopPropagation();
				discussion_format(textarea, kind);
			}
		}
	}

	/* --- Wiring --- */

	function discussion_wire_form(form) {
		var textarea = form.querySelector("[data-discussion-input]");
		var bar = form.querySelector("[data-discussion-bar]");
		var cancel = form.querySelector("[data-discussion-cancel]");

		if (!textarea || form.discussion_wired) {
			return;
		}

		form.discussion_wired = true;

		if (bar) {
			bar.hidden = false;
		}

		textarea.setAttribute("aria-haspopup", "listbox");
		textarea.setAttribute("aria-expanded", "false");
		textarea.setAttribute("aria-keyshortcuts", "Control+Enter Control+B Control+I Control+K");

		form.querySelectorAll("[data-discussion-tab]").forEach(function (button) {
			button.addEventListener("click", function () {
				discussion_show(form, button.getAttribute("data-discussion-tab"));
			});
		});

		form.querySelectorAll("[data-discussion-md]").forEach(function (button) {
			button.addEventListener("click", function () {
				discussion_show(form, "write");
				discussion_format(textarea, button.getAttribute("data-discussion-md"));
			});
		});

		textarea.addEventListener("input", function () {
			discussion_autogrow(textarea);
			discussion_complete(textarea);
		});
		textarea.addEventListener("keydown", discussion_keydown);
		textarea.addEventListener("blur", function () {
			window.setTimeout(function () { discussion_close_menu(textarea); }, 150);
		});

		/* A box inside a fold: Cancel closes the fold. */
		if (cancel) {
			cancel.hidden = false;
			cancel.addEventListener("click", function () {
				var fold = form.closest("details");

				discussion_show(form, "write");

				if (fold) {
					fold.open = false;
				}
			});
		}

		discussion_autogrow(textarea);
	}

	function wire_discussion(root) {
		var sections = Array.prototype.slice.call(root.querySelectorAll("[data-discussion]"));

		/* A panel swapped in after a post is its own root. */
		if (root.matches && root.matches("[data-discussion]")) {
			sections.push(root);
		}

		sections.forEach(function (section) {
			section.querySelectorAll("[data-discussion-form]").forEach(discussion_wire_form);

			/* Any Reply in a thread opens the box at its foot, naming
			 * whoever wrote a reply being answered. */
			section.querySelectorAll("[data-discussion-reply-to]").forEach(function (link) {
				link.addEventListener("click", function (event) {
					var fold = document.getElementById("reply-"
						+ link.getAttribute("data-discussion-reply-to"));
					var name = link.getAttribute("data-discussion-mention");
					var textarea;

					if (!fold) {
						return;
					}

					event.preventDefault();
					fold.open = true;
					textarea = fold.querySelector("[data-discussion-input]");

					if (name && textarea.value.indexOf("@" + name) < 0) {
						textarea.value = "@" + name + " " + textarea.value;
					}

					textarea.focus();
					textarea.setSelectionRange(textarea.value.length,
						textarea.value.length);
					discussion_autogrow(textarea);
					fold.scrollIntoView({ block: "nearest" });
				});
			});

			/* Editing happens where the words are: the body steps aside
			 * while its box is open. */
			section.querySelectorAll("[data-discussion-edit]").forEach(function (fold) {
				fold.addEventListener("toggle", function () {
					var article = fold.closest("[data-comment-id]");
					var body = article ? article.querySelector("[data-discussion-body]") : null;
					var textarea = fold.querySelector("[data-discussion-input]");

					if (body) {
						body.hidden = fold.open;
					}

					if (fold.open && textarea) {
						textarea.focus();
						textarea.setSelectionRange(textarea.value.length,
							textarea.value.length);
						discussion_autogrow(textarea);
					}
				});
			});

			/* A permalink is a link; with a clipboard it is copied. */
			section.querySelectorAll("[data-discussion-copy]").forEach(function (link) {
				link.addEventListener("click", function (event) {
					var url = new URL(link.getAttribute("href"), window.location.href).href;

					if (!navigator.clipboard || !window.isSecureContext) {
						return;
					}

					event.preventDefault();
					navigator.clipboard.writeText(url).then(function () {
						toast("Link to the comment copied", "", 2500);
					}, function () {
						window.location.assign(url);
					});
				});
			});
		});
	}

	/* ------------------------------------------------------------------ */
	/* Scroll entry                                                        */
	/* ------------------------------------------------------------------ */

	/*
	 * Content blocks settle into place as they scroll into view.
	 *
	 * The hidden state is opted into here rather than in the stylesheet:
	 * .reveal-ready goes on <html> only once this runs, so a browser with
	 * scripting off, or one where the script fails to parse, renders every
	 * block visible instead of a permanently blank page. That failure mode
	 * is the reason this pattern is usually a bad idea, and it is cheap to
	 * avoid.
	 *
	 * IntersectionObserver rather than a scroll listener: a scroll handler
	 * fires on every frame of every scroll for the life of the page, and
	 * this needs to know one thing once per element.
	 */
	function wireReveal(root) {
		var targets;
		var observer;
		var reduced;

		if (!window.IntersectionObserver) {
			return;
		}

		/* Honoured here as well as in the stylesheet: with motion off
		 * there is nothing to observe, so do not pay for the observer. */
		reduced = window.matchMedia
			&& window.matchMedia("(prefers-reduced-motion: reduce)").matches;

		if (reduced) {
			return;
		}

		targets = root.querySelectorAll(REVEAL_SELECTOR);

		if (!targets.length) {
			return;
		}

		document.documentElement.classList.add("reveal-ready");

		observer = new IntersectionObserver(function (entries) {
			entries.forEach(function (entry) {
				if (!entry.isIntersecting) {
					return;
				}

				entry.target.classList.add("revealed");

				/* Once shown, stop watching it and drop the compositor
				 * hint the transition needed. */
				observer.unobserve(entry.target);
				window.setTimeout(function () {
					entry.target.classList.add("reveal-done");
				}, 900);
			});
		}, { rootMargin: "0px 0px -8% 0px", threshold: 0.01 });

		Array.prototype.forEach.call(targets, function (el, index) {
			/*
			 * The cascade is capped and restarts per group. Uncapped, the
			 * twentieth card on a dense page waits 1.6s before appearing,
			 * which reads as the page being broken rather than as motion.
			 */
			el.setAttribute("data-reveal", "");
			el.style.setProperty("--reveal-index", String(index % 6));
			observer.observe(el);
		});
	}

	function updateColumnCounts(board) {
		Array.prototype.forEach.call(
			board.querySelectorAll(".board-column"),
			function (column) {
				var count = column.querySelectorAll("[data-ticket]").length;
				var label = column.querySelector(".count");
				var body = column.querySelector("[data-drop]");
				var empty = column.querySelector("[data-drop] > p");

				if (label) {
					label.textContent = String(count);
					label.setAttribute("aria-label",
						count + (count === 1 ? " ticket" : " tickets"));
				}

				/* The words an empty column shows, as the server draws them. */
				if (count > 0 && empty) {
					empty.remove();
				} else if (count === 0 && !empty && body) {
					empty = document.createElement("p");
					empty.className = "board-empty";
					empty.textContent = "Nothing here";
					body.appendChild(empty);
				}
			}
		);
	}

		wireShortcuts();
		wireCopyButtons();
		wireContentCopy();
		wireRowLinks(document);
		wireBoard(document);
		wireServerEvents();
		wireReveal(document);
		wireWidgetEditor();
		wireGridEditor();
		wireBulk();
		wireInbox();
		wireAssist(document);
		wireSecrets(document);
		scrollChatToBottom();
	}

	/*
	 * Item tooltips: the card is shown by CSS on hover (and on a focused
	 * link); this only moves it beside the pointer -- or beside the link,
	 * for the keyboard -- and keeps it inside the window. Delegated from
	 * the document once, so rows swapped in later need nothing.
	 */
	function placeItemTip(card, x, y) {
		var width = card.offsetWidth;
		var height = card.offsetHeight;
		var left = x + 16;
		var top = y + 16;

		if (left + width > window.innerWidth - 8) {
			left = Math.max(8, x - width - 16);
		}

		if (top + height > window.innerHeight - 8) {
			top = Math.max(8, window.innerHeight - height - 8);
		}

		card.style.left = left + "px";
		card.style.top = top + "px";
	}

	function itemTipCard(target) {
		var tip = target && target.closest ? target.closest(".item-tip") : null;
		var card = tip ? tip.querySelector(".item-tip-card") : null;

		return card && !card.classList.contains("is-static") ? card : null;
	}

	document.addEventListener("mousemove", function (event) {
		var card = itemTipCard(event.target);

		if (card) {
			placeItemTip(card, event.clientX, event.clientY);
		}
	});

	document.addEventListener("focusin", function (event) {
		var card = itemTipCard(event.target.querySelector ? event.target.querySelector(".item-tip") : null);
		var rect;

		if (card) {
			rect = event.target.getBoundingClientRect();
			placeItemTip(card, rect.left, rect.bottom);
		}
	});

	/*
	 * Every table with a heading row sorts and filters in place. A click
	 * on a heading reorders the rows already on the page by each cell's
	 * data-sort-value, or failing one its <time datetime>, or failing
	 * that its text read as a figure -- gold ("9,999g 98s"), money in any
	 * currency ("$1,234.56", "1,234.56 USD", "(5.00)"), a percent, a date
	 * ("2026-10-08 12:30", "8 Oct 2026"), an age ("12 min ago", "in 3 h")
	 * -- or as a name; rows with no value ("—") stay last either way; a
	 * second click turns it round; aria-sort marks it. A heading the
	 * server sorts by (data-sort-default) also puts its link's address in
	 * the location bar, so a reload asks for the same order. Tables of
	 * eight rows or more get a box that hides rows not matching what is
	 * typed. Without script, headings are what the server made.
	 *
	 * It is the default rather than a class to opt into because the
	 * tables nobody had marked were the ones found not sorting. What is
	 * left out is left out because sorting it would be wrong, and
	 * sortRefusal() says each reason.
	 *
	 * A table paged on the server (data-server-sort: Browse, the
	 * inventory, every record list) cannot sort here, since a heading
	 * must sort every page; its headings and pager fetch the next order
	 * and swap only the table's card, so the page around it stays put.
	 */
	var MONTHS = ["jan", "feb", "mar", "apr", "may", "jun", "jul", "aug", "sep", "oct", "nov", "dec"];
	/* Only a month's name or its abbreviation: "Mayor 2026" is a name. */
	var MONTH_NAME = /^(jan(uary)?|feb(ruary)?|mar(ch)?|apr(il)?|may|june?|july?|aug(ust)?|sept?(ember)?|oct(ober)?|nov(ember)?|dec(ember)?)$/i;
	var AGE_UNITS = {
		s: 1, sec: 1, second: 1, m: 60, min: 60, minute: 60, h: 3600, hr: 3600, hour: 3600,
		d: 86400, day: 86400, w: 604800, wk: 604800, week: 604800,
		mo: 2592000, month: 2592000, y: 31536000, yr: 31536000, year: 31536000
	};

	function cellText(cell) {
		var value;
		var time;
		var text;

		if (!cell) {
			return null;
		}

		value = cell.getAttribute("data-sort-value");
		if (value !== null) {
			return value;
		}

		text = cell.textContent.replace(/\s+/g, " ").trim();

		/* "3h" is for reading; the moment is in the attribute. Only when
		 * the time is what the cell says, though: a venue's name with its
		 * price's age beside it sorts by the name. A "stale" flag is part
		 * of the age, not other content. */
		time = cell.querySelector ? cell.querySelector("time[datetime]") : null;
		if (time && Array.prototype.reduce.call(cell.querySelectorAll(".price-age-flag"), function (left, flag) {
			return left.replace(flag.textContent, "");
		}, text.replace(time.textContent.replace(/\s+/g, " ").trim(), "")).trim() === "") {
			return time.getAttribute("datetime");
		}

		return (text === "" || /^[—–\-]+$/.test(text)) ? null : text;
	}

	/* A calendar date or moment as milliseconds since the epoch, read as
	 * UTC unless it names an offset; NaN when it is not one. */
	function cellDate(text) {
		var iso = /^(\d{4})-(\d{2})(?:-(\d{2})(?:[T ](\d{2}):(\d{2})(?::(\d{2})(\.\d+)?)?)?)?\s*(Z|UTC|GMT|[+\-]\d{2}:?\d{2})?$/i.exec(text);
		var week = /^(\d{4})-W(\d{2})$/.exec(text);
		var named = /^(?:[A-Za-z]{3,9},?\s+|Week of\s+)?(?:(\d{1,2})\s+)?([A-Za-z]{3,9})\.?\s+(?:(\d{1,2}),?\s+)?(\d{4})(?:,?\s+(\d{1,2}):(\d{2}))?(?:\s*(?:UTC|GMT|Z))?$/i.exec(text);
		var age = /^(?:(in)\s+)?(\d+)\s*([a-z]+?)s?(\s+ago)?$/i.exec(text);
		var ms;
		var offset;
		var month;
		var unit;

		if (iso) {
			ms = Date.UTC(+iso[1], +iso[2] - 1, iso[3] ? +iso[3] : 1, iso[4] ? +iso[4] : 0,
			              iso[5] ? +iso[5] : 0, iso[6] ? +iso[6] : 0,
			              iso[7] ? Math.round(parseFloat(iso[7]) * 1000) : 0);
			offset = iso[8] ? /^([+\-])(\d{2}):?(\d{2})$/.exec(iso[8]) : null;
			if (offset) {
				ms -= (offset[1] === "-" ? -1 : 1) * ((+offset[2] * 60) + (+offset[3])) * 60000;
			}
			return ms;
		}

		if (week) {
			return Date.UTC(+week[1], 0, 1) + ((+week[2] - 1) * 604800000);
		}

		if (named) {
			month = MONTH_NAME.test(named[2]) ? MONTHS.indexOf(named[2].slice(0, 3).toLowerCase()) : -1;
			if (month >= 0 && !(named[1] && named[3])) {
				return Date.UTC(+named[4], month, +(named[1] || named[3] || 1),
				                named[5] ? +named[5] : 0, named[6] ? +named[6] : 0);
			}
		}

		if (/^(just )?now$/i.test(text)) {
			return Date.now();
		}

		/* An age needs its "ago" or "in": "3 h" alone is a duration. */
		if (age && (age[1] || age[4]) && !(age[1] && age[4])) {
			unit = AGE_UNITS[age[3].toLowerCase()];
			if (unit) {
				return Date.now() + ((age[1] ? 1 : -1) * +age[2] * unit * 1000);
			}
		}

		return NaN;
	}

	/* A cell's text as a number: gold in copper, a date or age in
	 * milliseconds, money in any currency, a percent, a plain figure;
	 * NaN when it is not one. */
	function cellNumber(text) {
		var gold = /^(-?)(?:([\d,]+)g)?\s*(?:(\d+)s)?\s*(?:(\d+)c)?$/.exec(text);
		var when;
		var s;
		var negative = false;
		var m;

		if (gold && (gold[2] || gold[3] || gold[4])) {
			return (gold[1] ? -1 : 1) * ((parseInt((gold[2] || "0").replace(/,/g, ""), 10) * 10000) +
			                             (parseInt(gold[3] || "0", 10) * 100) + parseInt(gold[4] || "0", 10));
		}

		when = cellDate(text);
		if (!isNaN(when)) {
			return when;
		}

		/* Accountants write a negative in brackets, "(5.00)"; a minus
		 * can come before or after the symbol ("-$5", "$-5"). */
		s = text.replace(/[   ]/g, " ").replace(/−/g, "-").trim();
		if (/^\(.*\)$/.test(s)) {
			negative = true;
			s = s.slice(1, -1).trim();
		}

		m = /^([+\-])?\s*(?:[A-Z][A-Z0-9_]{1,15}\s+)?([+\-])?\s*(?:(?:[A-Z]{1,3})?[^\w\s.,+\-()%]{1,2})?\s*([+\-])?\s*(\d[\d,]*(?:\.\d+)?|\.\d+)\s*(?:%|[A-Za-z][A-Za-z0-9_]{0,15}|[^\w\s.,+\-()%]{1,2})?$/.exec(s);
		if (!m) {
			return NaN;
		}

		if (m[1] === "-" || m[2] === "-" || m[3] === "-") {
			negative = !negative;
		}

		return (negative ? -1 : 1) * parseFloat(m[4].replace(/,/g, ""));
	}

	/* A value as a number for a numeric column: a plain figure as it is,
	 * anything else parsed. */
	function sortNumber(value) {
		return (value !== null && parseFloat(value) == value) ? parseFloat(value) : cellNumber(value);
	}

	/*
	 * Why a table must not sort here, or null when it may. Each reason is
	 * a case where a different order is a wrong one, not just a new one.
	 */
	function sortRefusal(table) {
		var refusal = null;

		if (table.matches("[data-no-sort], .chart-data, .visually-hidden") || table.closest("[data-no-sort]")) {
			return "marked";
		}

		/* Paged: a heading must sort every page, which only the server can. */
		if (table.hasAttribute("data-server-sort")) {
			return "server";
		}

		/* No heading row to click; and stacked headings would leave the
		 * column a heading names a guess. */
		if (!table.tHead || table.tHead.rows.length !== 1 || table.tBodies.length === 0) {
			return "no heading";
		}

		Array.prototype.forEach.call(table.tBodies, function (tbody) {
			if (refusal) {
				return;
			}

			/* A line editor: its rows are posted in order, and its script
			 * keeps them. */
			if (tbody.hasAttribute("data-lines")) {
				refusal = "editor";
				return;
			}

			Array.prototype.forEach.call(tbody.rows, function (row) {
				if (refusal) {
					return;
				}

				Array.prototype.forEach.call(row.cells, function (cell) {
					/* A cell over several rows ties them together. */
					if ((cell.rowSpan || 1) > 1) {
						refusal = "rowspan";
					}
				});

				/* A field posted by a form outside its own row: moving the
				 * row moves it in what the form sends. A form inside the
				 * row, or a tick box, is the row's own and goes with it. */
				Array.prototype.forEach.call(row.querySelectorAll("input, select, textarea"), function (control) {
					if (control.type === "checkbox" || control.type === "radio" ||
					    control.type === "submit" || control.type === "button") {
						return;
					}

					if (!control.form || !row.contains(control.form)) {
						refusal = "form controls";
					}
				});
			});
		});

		return refusal;
	}

	/* A heading row's cell for a column, counting spans; null when a
	 * cell spanning several columns covers it. */
	function cellAt(row, column) {
		var position = 0;
		var i;

		for (i = 0; i < row.cells.length; i++) {
			if (position === column) {
				return row.cells[i];
			}

			position += row.cells[i].colSpan || 1;

			if (position > column) {
				return null;
			}
		}

		return null;
	}

	/* A row that heads a group ("No realm", a login), or says the table
	 * is empty: it stays where it is and the rows under it sort among
	 * themselves. */
	function isDivider(row) {
		var first = row.cells[0];

		return !first || (row.cells.length === 1 && (first.colSpan || 1) > 1) ||
		       first.getAttribute("scope") === "rowgroup";
	}

	/* A total left in the body: it stays at the foot of its group. */
	function isPinned(row) {
		return /(^|\s)(total|subtotal|summary)(\s|$)/.test(row.className || "") ||
		       row.hasAttribute("data-sort-pin") ||
		       (row.cells.length > 1 && (row.cells[0].colSpan || 1) > 1);
	}

	function sortTableBy(heading) {
		var table = heading.closest("table");
		var headings = heading.parentNode.children;
		var type = heading.getAttribute("data-sort-type") || "auto";
		var current = heading.getAttribute("aria-sort");
		var column = 0;
		var keyed = [];
		var groups = [];
		var parsed = 0;
		var present = 0;
		var descending;
		var numeric;
		var i;

		if (!table || sortRefusal(table)) {
			return;
		}

		for (i = 0; i < headings.length && headings[i] !== heading; i++) {
			column += headings[i].colSpan || 1;
		}

		/* Each run of rows between dividers sorts on its own, its totals
		 * after it. */
		Array.prototype.forEach.call(table.tBodies, function (tbody) {
			var group = { divider: null, rows: [], pinned: [] };

			groups.push({ tbody: tbody, groups: [group] });
			Array.prototype.forEach.call(tbody.rows, function (row) {
				var value;

				if (isDivider(row)) {
					group = { divider: row, rows: [], pinned: [] };
					groups[groups.length - 1].groups.push(group);
					return;
				}

				if (isPinned(row)) {
					group.pinned.push(row);
					return;
				}

				value = cellText(cellAt(row, column));
				keyed.push({ row: row, value: value, index: keyed.length, group: group });

				if (value !== null) {
					present++;
					parsed += isNaN(sortNumber(value)) ? 0 : 1;
				}
			});
		});

		/* Numeric when nearly every value reads as one: a "n/a" or a
		 * "never" in a column of figures sorts last, not alphabetically. */
		numeric = type === "num" || (type === "auto" && present > 0 && parsed >= Math.ceil(present * 0.8));

		keyed.forEach(function (entry) {
			entry.key = entry.value === null ? null : numeric ? sortNumber(entry.value) : entry.value;
			if (numeric && isNaN(entry.key)) {
				entry.key = null;
			}
		});

		descending = current ? current === "ascending"
		                     : (heading.getAttribute("data-sort-default") === "desc" ||
		                        (!heading.hasAttribute("data-sort-default") && numeric));

		keyed.sort(function (a, b) {
			var order;

			if ((a.key === null) !== (b.key === null)) {
				return a.key === null ? 1 : -1;
			}

			order = a.key === null ? 0
			      : numeric ? a.key - b.key
			      : a.key.localeCompare(b.key, undefined, { sensitivity: "base", numeric: true });

			if (order === 0) {
				return a.index - b.index;
			}

			return descending ? -order : order;
		});

		keyed.forEach(function (entry) { entry.group.rows.push(entry); });
		groups.forEach(function (body) {
			body.groups.forEach(function (each) {
				if (each.divider) {
					body.tbody.appendChild(each.divider);
				}

				each.rows.forEach(function (entry) { body.tbody.appendChild(entry.row); });
				each.pinned.forEach(function (row) { body.tbody.appendChild(row); });
			});
		});

		for (i = 0; i < headings.length; i++) {
			if (headings[i] !== heading) {
				headings[i].removeAttribute("aria-sort");
			}
		}

		heading.setAttribute("aria-sort", descending ? "descending" : "ascending");
	}

	/* The rows a filter or a count is about: neither dividers nor totals. */
	function dataRows(table) {
		var rows = [];

		Array.prototype.forEach.call(table.tBodies, function (tbody) {
			Array.prototype.forEach.call(tbody.rows, function (row) {
				if (!isDivider(row) && !isPinned(row)) {
					rows.push(row);
				}
			});
		});

		return rows;
	}

	/* A filter box over a table: rows whose text does not contain what is
	 * typed are hidden, a group heading with nothing left under it too,
	 * and a count says how many show. A table marked data-filter has one
	 * at any length (an item's realms: two today, eighty tomorrow), with
	 * data-filter-placeholder for its prompt. */
	function addTableFilter(table) {
		var anchor = table.closest(".table-wrap, .md-table") || table;
		var total = dataRows(table).length;
		var box;
		var input;
		var count;

		if (total < (table.hasAttribute("data-filter") ? 1 : 8) ||
		    table.hasAttribute("data-filter-wired") || table.hasAttribute("data-no-filter")) {
			return;
		}

		table.setAttribute("data-filter-wired", "");
		box = document.createElement("div");
		box.className = "table-filter";
		input = document.createElement("input");
		input.type = "search";
		input.placeholder = table.getAttribute("data-filter-placeholder") || "Filter rows…";
		input.setAttribute("aria-label", "Filter the rows of this table");
		count = document.createElement("span");
		count.className = "muted";
		box.appendChild(input);
		box.appendChild(count);
		anchor.parentNode.insertBefore(box, anchor);
		table.tableFilterInput = input;

		input.addEventListener("input", function () {
			var needle = input.value.trim().toLocaleLowerCase();
			var narrowed = !!table.querySelector("tr[data-group-out]");
			var shown = 0;

			Array.prototype.forEach.call(table.tBodies, function (tbody) {
				var divider = null;
				var any = false;

				function closeGroup() {
					if (divider) {
						divider.hidden = needle !== "" && !any;
					}
				}

				Array.prototype.forEach.call(tbody.rows, function (row) {
					var match;

					if (isDivider(row)) {
						closeGroup();
						divider = row;
						any = false;
						return;
					}

					if (isPinned(row)) {
						return;
					}

					/* A row a group picker left out stays out whatever is typed. */
					match = !row.hasAttribute("data-group-out") &&
						(needle === "" || row.textContent.toLocaleLowerCase().indexOf(needle) >= 0);
					row.hidden = !match;
					shown += match ? 1 : 0;
					any = any || match;
				});

				closeGroup();
			});

			count.textContent = (needle === "" && !narrowed) ? "" : shown + " of " + total;
		});

		/* Drawn already narrowed to a group: say so from the start. */
		if (table.querySelector("tr[data-group-out]")) {
			input.dispatchEvent(new Event("input"));
		}
	}

	/*
	 * A group picker over a table (select[data-group-filter] naming the
	 * table's id): each row lists the groups it is in (data-groups, values
	 * split by spaces), and picking one hides the rest in place -- an
	 * item's realms narrowed to "My characters" or a saved group -- with
	 * the text filter still applying to what is left. An empty value is
	 * every row. The card's [data-group-heading] takes the option's name
	 * (its data-all for none), and the address keeps the choice, so a
	 * reload or a shared link shows the same rows. The select is in a GET
	 * form, so without script its Show button asks the server instead.
	 */
	document.addEventListener("change", function (event) {
		var select = event.target.closest ? event.target.closest("select[data-group-filter]") : null;
		var table;
		var value;
		var card;
		var heading;
		var url;

		if (!select) {
			return;
		}

		table = document.getElementById(select.getAttribute("data-group-filter"));

		if (!table) {
			return;
		}

		value = select.value;
		dataRows(table).forEach(function (row) {
			var groups = (row.getAttribute("data-groups") || "").split(" ");
			var out = value !== "" && groups.indexOf(value) < 0;

			if (out) {
				row.setAttribute("data-group-out", "");
			} else {
				row.removeAttribute("data-group-out");
			}
			row.hidden = out;
		});

		if (table.tableFilterInput) {
			table.tableFilterInput.dispatchEvent(new Event("input"));
		}

		card = select.closest(".card");
		heading = card ? card.querySelector("[data-group-heading]") : null;

		if (heading) {
			heading.textContent = value === "" ? heading.getAttribute("data-all")
				: select.options[select.selectedIndex].textContent;
		}

		try {
			url = new URL(window.location.href);
			if (value === "") {
				url.searchParams.delete(select.name);
			} else {
				url.searchParams.set(select.name, value);
			}
			window.history.replaceState(window.history.state, "", url.toString());
		} catch (ignored) {
			/* An address that cannot be rewritten only loses the reload. */
		}
	});

	/* Headings without a link become buttons, so every column sorts. */
	function wireSortableTables(root) {
		Array.prototype.forEach.call((root || document).querySelectorAll("table:not([data-sort-wired])"), function (table) {
			table.setAttribute("data-sort-wired", "");

			if (sortRefusal(table)) {
				return;
			}

			table.setAttribute("data-client-sort", "");
			Array.prototype.forEach.call(table.tHead.rows[0].cells, function (heading) {
				var button;

				if (heading.hasAttribute("data-no-sort")) {
					return;
				}

				if (!heading.hasAttribute("data-sort-type")) {
					heading.setAttribute("data-sort-type", "auto");
				}

				/* A column with no visible name ("Remove", "Export" for a
				 * screen reader) is a column of controls, not of values. */
				if (heading.querySelector("a, button, input, select") ||
				    heading.textContent.trim() === "" ||
				    Array.prototype.reduce.call(heading.querySelectorAll(".visually-hidden"), function (left, hidden) {
					    return left.replace(hidden.textContent, "");
				    }, heading.textContent).trim() === "") {
					return;
				}

				button = document.createElement("button");
				button.type = "button";
				button.className = "th-sort";
				while (heading.firstChild) {
					button.appendChild(heading.firstChild);
				}
				heading.appendChild(button);
			});

			addTableFilter(table);
		});
	}

	document.addEventListener("click", function (event) {
		var control = event.target.closest ? event.target.closest("table[data-client-sort] th a, " +
		                                                           "table[data-client-sort] th button.th-sort")
		                                   : null;
		var heading = control ? control.closest("th") : null;
		var next;

		if (!heading || !heading.hasAttribute("data-sort-type") ||
		    event.button !== 0 || event.metaKey || event.ctrlKey || event.shiftKey || event.altKey) {
			return;
		}

		/* An editor that grew form rows since the page loaded: the link
		 * (if any) does what it says. */
		if (sortRefusal(heading.closest("table"))) {
			return;
		}

		event.preventDefault();
		sortTableBy(heading);

		/* A server-sorted heading: the address of this order, for a reload
		 * or a shared link, and its next link turned round. */
		if (control.tagName === "A" && heading.hasAttribute("data-sort-default")) {
			try {
				next = new URL(control.href, window.location.href);
				next.searchParams.set("dir", heading.getAttribute("aria-sort") === "descending" ? "desc" : "asc");
				window.history.replaceState(null, "", next.pathname + next.search);
				next.searchParams.set("dir", heading.getAttribute("aria-sort") === "descending" ? "asc" : "desc");
				control.href = next.pathname + next.search;
			} catch (ignored) {
				/* an old browser keeps the page sorted and the address as it was */
			}
		}
	});

	/* What a server-sorted table's answer replaces: its card, which holds
	 * the pager too, so "Page 2 of 9" and the Next link follow the order. */
	function sortRegion(table) {
		return table.closest("[data-sort-region]") || table.closest(".card") ||
		       table.closest(".table-wrap") || table;
	}

	/* A GET form beside the table carries the order in hidden fields
	 * (Browse's "Show" keeps sort and dir); without the answer's copies a
	 * later filter would ask for the order before this one. */
	function syncHiddenState(fresh, region) {
		var mine = document.querySelectorAll("form");
		var theirs = fresh.querySelectorAll("form");
		var i;

		if (mine.length !== theirs.length) {
			return;
		}

		for (i = 0; i < mine.length; i++) {
			if (region.contains(mine[i]) || (mine[i].getAttribute("method") || "get").toLowerCase() !== "get" ||
			    mine[i].getAttribute("action") !== theirs[i].getAttribute("action")) {
				continue;
			}

			Array.prototype.forEach.call(mine[i].querySelectorAll("input[type=hidden][name]"), function (input) {
				input.parentNode.removeChild(input);
			});
			Array.prototype.forEach.call(theirs[i].querySelectorAll("input[type=hidden][name]"), function (input) {
				mine[i].appendChild(document.importNode(input, true));
			});
		}
	}

	/* Fetch @url and swap the server-sorted table's region for the one in
	 * the answer; anything unexpected becomes the ordinary page load it
	 * replaced. */
	function swapServerTable(table, url, push, focusColumn) {
		var region = sortRegion(table);
		var index = Array.prototype.indexOf.call(document.querySelectorAll("table[data-server-sort]"), table);

		if (!window.fetch || !window.DOMParser || index < 0) {
			window.location.assign(url);
			return;
		}

		region.setAttribute("aria-busy", "true");
		window.fetch(url, { credentials: "same-origin", headers: { "Accept": "text/html" } })
			.then(function (response) {
				/* A redirect is the login page or somewhere else entirely. */
				if (!response.ok || response.redirected) {
					throw new Error("HTTP " + response.status);
				}
				return response.text();
			})
			.then(function (html) {
				var fresh = new DOMParser().parseFromString(html, "text/html");
				var next = fresh.querySelectorAll("table[data-server-sort]")[index];
				var replacement;
				var target;

				if (!next) {
					throw new Error("the answer has no such table");
				}

				replacement = document.importNode(sortRegion(next), true);
				syncHiddenState(fresh, region);
				region.parentNode.replaceChild(replacement, region);

				if (push) {
					if (!window.history.state || !window.history.state.ventureSort) {
						window.history.replaceState({ ventureSort: true }, "", window.location.href);
					}
					window.history.pushState({ ventureSort: true }, "", url);
				}

				replacement.dispatchEvent(new CustomEvent("htmx:afterSwap", {
					bubbles: true, detail: { target: replacement }
				}));

				/* The ticks start clear in the answer; the bulk bar should
				 * say so. */
				target = replacement.querySelector("[data-bulk-id]");
				if (target) {
					target.dispatchEvent(new Event("change", { bubbles: true }));
				}

				/* Keep the keyboard where it was: on the same heading. */
				if (focusColumn >= 0) {
					target = replacement.querySelector("table[data-server-sort]");
					target = target && target.tHead ? target.tHead.rows[0].cells[focusColumn] : null;
					target = target ? target.querySelector("a") : null;
					if (target) {
						target.focus();
					}
				}
			})
			.catch(function () {
				window.location.assign(url);
			});
	}

	document.addEventListener("click", function (event) {
		var link = event.target.closest ? event.target.closest("a[href]") : null;
		var heading;
		var table = null;
		var pager;

		if (!link || event.defaultPrevented || event.button !== 0 ||
		    event.metaKey || event.ctrlKey || event.shiftKey || event.altKey ||
		    (link.target && link.target !== "_self")) {
			return;
		}

		heading = link.closest("th");
		if (heading && heading.closest("thead")) {
			table = heading.closest("table[data-server-sort]");
		} else {
			pager = link.closest(".pager");
			if (pager) {
				table = pager.parentNode.querySelector("table[data-server-sort]");
				if (table && !sortRegion(table).contains(pager)) {
					table = null;
				}
			}
		}

		if (!table || link.origin !== window.location.origin) {
			return;
		}

		event.preventDefault();
		swapServerTable(table, link.href, true,
		                heading ? Array.prototype.indexOf.call(heading.parentNode.children, heading) : -1);
	});

	/*
	 * Charts, redrawn where they are shown. The server draws every line
	 * and bar chart as SVG (src/web/venture-web-chart.c), so a chart reads
	 * without script and prints; beside its hidden table of figures it
	 * carries the raw numbers in script[data-plot]. This redraws it from
	 * those, at the width it is actually shown -- the server's drawing is
	 * scaled to the card, which made its text huge on a wide screen --
	 * and adds what paper cannot: a readout under the pointer or the
	 * arrow keys, series to switch off, a range to drag and zoom into, the
	 * low, high, latest and change of what is in view, the table, and a
	 * CSV of it. Every figure shown is the table's text, as the server
	 * formatted it; only the axis ticks are formatted here. Colour stays
	 * the stylesheets': every mark is currentColor and a class.
	 */
	var PLOT_NS = "http://www.w3.org/2000/svg";
	var PLOT_CHAR = 6.8;
	var PLOT_SERIES = 4;

	function plotEsc(text) {
		return String(text).replace(/[&<>"']/g, function (c) {
			return { "&": "&amp;", "<": "&lt;", ">": "&gt;", "\"": "&quot;", "'": "&#39;" }[c];
		});
	}

	function plotNum(value) {
		return (Math.round(value * 10) / 10).toString();
	}

	/* The same round steps as the server: 1, 2, 2.5 or 5 times ten to a power. */
	function plotNiceStep(span, integral) {
		var raw = span / 4;
		var magnitude;
		var fraction;
		var step;

		if (!isFinite(raw) || raw <= 0) {
			raw = 1;
		}

		magnitude = Math.pow(10, Math.floor(Math.log(raw) / Math.LN10));
		fraction = raw / magnitude;
		step = fraction <= 1 ? 1 : fraction <= 2 ? 2 : fraction <= 2.5 ? 2.5 : fraction <= 5 ? 5 : 10;
		step *= magnitude;

		if (integral && step !== Math.floor(step)) {
			step = Math.max(1, Math.floor(step));
		}

		return step;
	}

	function plotScale(low, high, integral) {
		var nonNegative = low >= 0;
		var pad = high <= low
			? (integral ? 1 : (low === 0 ? 1 : Math.abs(low) * 0.1))
			: (high - low) * 0.04;
		var step;
		var scale;

		low -= pad;
		high += pad;

		if (nonNegative && low < 0) {
			low = 0;
		}

		step = plotNiceStep(high - low, integral);
		scale = { step: step, low: Math.floor(low / step) * step, high: Math.ceil(high / step) * step };

		if (scale.high <= scale.low) {
			scale.high = scale.low + step;
		}

		scale.n = Math.round((scale.high - scale.low) / step);
		return scale;
	}

	function plotDecimals(step) {
		var d = 0;

		while (d < 6 && Math.abs(step * Math.pow(10, d) - Math.round(step * Math.pow(10, d))) > 1e-6) {
			d++;
		}

		return d;
	}

	/*
	 * A tick's label in its axis's unit: "2,600g", "$1,250", "12.5%",
	 * past a million "1.25M g". Ticks are round, so the coins below a
	 * gold piece never show; the readout has the exact figure.
	 */
	function plotTick(axis, value, step) {
		var kind = axis ? axis.kind : "number";
		var scale = 1;
		var pre = "";
		var suf = kind === "percent" ? "%" : "";
		var big = "";
		var digits;
		var v;
		var s;

		if (kind === "money") {
			var table = coinRead();
			var units = table && axis.cur ? table[String(axis.cur).toUpperCase()] : null;

			if (units && units.length) {
				return coinFormat(units, value);
			}

			scale = Math.pow(10, axis.exp || 0);
			pre = axis.pre || "";
			suf = axis.suf || "";
		}

		v = value / scale;
		s = step / scale;

		if (Math.abs(v) >= 1e6 && s >= 1e4) {
			v /= 1e6;
			s /= 1e6;
			big = "M";
		}

		digits = plotDecimals(s);
		return (v < -1e-12 ? "-" : "") + pre
			+ Math.abs(v).toLocaleString("en-US", { minimumFractionDigits: digits, maximumFractionDigits: digits })
			+ big + (big && /^[A-Za-z]/.test(suf) ? " " : "") + suf;
	}

	function plotFinite(value) {
		return typeof value === "number" && isFinite(value);
	}

	/* The chart's figures: the JSON's numbers, the table's names and text. */
	function plotRead(figure, script) {
		var spec;
		var table = figure.querySelector("table");
		var head;
		var rows;
		var p;
		var s;
		var i;

		try {
			spec = JSON.parse(script.textContent);
		} catch (e) {
			return null;
		}

		if (!table || !table.tHead || !table.tBodies.length || !spec || !spec.v || !spec.v.length
		    || spec.v.length > PLOT_SERIES) {
			return null;
		}

		head = table.tHead.rows[0].cells;
		rows = table.tBodies[0].rows;
		p = {
			figure: figure, table: table, kind: spec.kind === "bar" ? "bar" : "line",
			values: spec.v, secondary: spec.sec || [], axis: spec.axis || [],
			names: [], labels: [], text: [], hidden: [],
			n: rows.length, from: 0, to: rows.length - 1, hover: -1, drag: null, geo: null,
			title: (figure.querySelector("svg title") || { textContent: "Chart" }).textContent
		};

		for (s = 0; s < spec.v.length; s++) {
			if (!spec.v[s] || spec.v[s].length !== p.n) {
				return null;
			}

			p.names.push(head[s + 1] ? head[s + 1].textContent : "");
			p.text.push([]);
			p.hidden.push(false);
		}

		for (i = 0; i < rows.length; i++) {
			p.labels.push(rows[i].cells[0] ? rows[i].cells[0].textContent : "");

			for (s = 0; s < spec.v.length; s++) {
				p.text[s].push(rows[i].cells[s + 1] ? rows[i].cells[s + 1].textContent : "");
			}
		}

		return p.n > 0 ? p : null;
	}

	function plotButton(label, onClick) {
		var button = document.createElement("button");

		button.type = "button";
		button.className = "btn btn-sm";
		button.textContent = label;
		button.addEventListener("click", onClick);
		return button;
	}

	function plotSide(p, s) {
		return p.kind === "bar" ? 0 : (p.secondary[s] ? 1 : 0);
	}

	function plotY(geo, side, value) {
		var scale = geo.scales[side];

		return geo.bottom - (geo.bottom - geo.top) * (value - scale.low) / (scale.high - scale.low);
	}

	/* Draws the whole chart for the current width, window and series. */
	function plotDraw(p) {
		var width = p.holder.clientWidth;
		var height;
		var bar = p.kind === "bar";
		var ranges = [null, null];
		var axisOf = [-1, -1];
		var scales = [null, null];
		var ticks = [[], []];
		var widest = [0, 0];
		var html = [];
		var count = p.to - p.from;
		var geo;
		var left;
		var right;
		var top = 10;
		var bottom;
		var areaSeries = -1;
		var labelWidth = 0;
		var every;
		var side;
		var s;
		var i;
		var k;

		if (!width) {
			return;
		}

		height = Math.max(200, Math.min(340, Math.round(width * 0.34)));

		for (s = 0; s < p.values.length; s++) {
			if (p.hidden[s] || (bar && s > 0)) {
				continue;
			}

			side = plotSide(p, s);

			for (i = p.from; i <= p.to; i++) {
				var v = p.values[s][i];

				if (!plotFinite(v)) {
					continue;
				}

				if (!ranges[side]) {
					ranges[side] = { low: v, high: v, integral: true };
					axisOf[side] = s;
				}

				ranges[side].low = Math.min(ranges[side].low, v);
				ranges[side].high = Math.max(ranges[side].high, v);
				ranges[side].integral = ranges[side].integral && v === Math.floor(v);
			}
		}

		for (side = 0; side < 2; side++) {
			if (!ranges[side]) {
				continue;
			}

			if (bar) {
				ranges[side].low = Math.min(ranges[side].low, 0);
				ranges[side].high = Math.max(ranges[side].high, 0);
			}

			scales[side] = plotScale(ranges[side].low, ranges[side].high, ranges[side].integral);

			for (k = 0; k <= scales[side].n; k++) {
				var text = plotTick(p.axis[axisOf[side]], scales[side].low + scales[side].step * k,
				                    scales[side].step);

				ticks[side].push(text);
				widest[side] = Math.max(widest[side], text.length * PLOT_CHAR);
			}
		}

		left = scales[0] ? Math.max(28, widest[0] + 14) : 14;
		right = width - (scales[1] ? Math.max(28, widest[1] + 14) : 16);
		bottom = height - 26;
		geo = {
			left: left, right: right, top: top, bottom: bottom, width: width, height: height,
			scales: scales, bar: bar,
			band: (right - left) / (count + 1),
			x: function (index) {
				if (bar) {
					return left + (index - p.from + 0.5) * (right - left) / (count + 1);
				}

				return count > 0 ? left + (index - p.from) * (right - left) / count : (left + right) / 2;
			}
		};
		p.geo = geo;

		/* The rules and their labels, the right side's only where the left has none. */
		for (side = 0; side < 2; side++) {
			if (!scales[side]) {
				continue;
			}

			for (k = 0; k <= scales[side].n; k++) {
				var y = bottom - (bottom - top) * k / scales[side].n;

				if (side === 0 || !scales[0]) {
					html.push("<line class=\"plot-grid\" stroke=\"currentColor\" x1=\"" + plotNum(left)
					          + "\" x2=\"" + plotNum(right) + "\" y1=\"" + plotNum(y) + "\" y2=\""
					          + plotNum(y) + "\"/>");
				}

				html.push("<text class=\"plot-axis\" fill=\"currentColor\" x=\""
				          + plotNum(side === 0 ? left - 8 : right + 8) + "\" y=\"" + plotNum(y + 4)
				          + "\" text-anchor=\"" + (side === 0 ? "end" : "start") + "\">"
				          + plotEsc(ticks[side][k]) + "</text>");
			}
		}

		/* The bottom labels: as many as fit, the end ones kept inside. */
		for (i = p.from; i <= p.to; i++) {
			labelWidth = Math.max(labelWidth, p.labels[i].length * PLOT_CHAR);
		}

		every = Math.max(1, Math.ceil((count + 1) / Math.max(1, Math.floor((right - left) / (labelWidth + 18)))));

		for (i = p.from; i <= p.to; i += every) {
			var lx = geo.x(i);
			var half = p.labels[i].length * PLOT_CHAR / 2;
			var anchor = "middle";

			if (lx - half < 0) {
				anchor = "start";
				lx = Math.max(0, lx - half);
			} else if (lx + half > width) {
				anchor = "end";
				lx = Math.min(width, lx + half);
			}

			html.push("<text class=\"plot-axis\" fill=\"currentColor\" x=\"" + plotNum(lx) + "\" y=\""
			          + plotNum(height - 8) + "\" text-anchor=\"" + anchor + "\">" + plotEsc(p.labels[i])
			          + "</text>");
		}

		if (bar && scales[0]) {
			var zero = plotY(geo, 0, 0);

			for (i = p.from; i <= p.to; i++) {
				var bv = p.values[0][i];
				var by;

				if (!plotFinite(bv)) {
					continue;
				}

				by = plotY(geo, 0, bv);
				html.push("<rect class=\"plot-col\" data-i=\"" + i + "\" fill=\"currentColor\" x=\""
				          + plotNum(geo.x(i) - geo.band * 0.36) + "\" y=\"" + plotNum(Math.min(by, zero))
				          + "\" width=\"" + plotNum(Math.max(1, geo.band * 0.72)) + "\" height=\""
				          + plotNum(Math.max(Math.abs(zero - by), 1)) + "\"/>");
			}

			html.push("<line class=\"plot-zero\" stroke=\"currentColor\" x1=\"" + plotNum(left) + "\" x2=\""
			          + plotNum(right) + "\" y1=\"" + plotNum(zero) + "\" y2=\"" + plotNum(zero) + "\"/>");
		}

		/* The lines, last first so the first series is drawn on top. */
		for (s = p.values.length - 1; !bar && s >= 0; s--) {
			if (!p.hidden[s] && plotSide(p, s) === 0 && scales[0]) {
				areaSeries = s;
			}
		}

		for (s = p.values.length - 1; !bar && s >= 0; s--) {
			var line = [];
			var area = [];
			var bridge = [];
			var dots = [];
			var run = [];
			var previous = -1;
			var seen = 0;
			var cls = "plot-s" + (s + 1);

			side = plotSide(p, s);

			if (p.hidden[s] || !scales[side]) {
				continue;
			}

			for (i = p.from; i <= p.to; i++) {
				if (plotFinite(p.values[s][i])) {
					seen++;
				}
			}

			for (i = p.from; i <= p.to + 1; i++) {
				var value = i <= p.to ? p.values[s][i] : null;

				if (plotFinite(value)) {
					var px = geo.x(i);
					var py = plotY(geo, side, value);

					if (previous >= 0 && previous < i - 1) {
						bridge.push("M" + plotNum(geo.x(previous)) + " "
						            + plotNum(plotY(geo, side, p.values[s][previous])) + " L"
						            + plotNum(px) + " " + plotNum(py));
					}

					run.push([px, py]);
					previous = i;
					continue;
				}

				/* Dots where something was seen: every point when there
				 * are few, else a lone point and each end of a run, so a
				 * bridge visibly starts and stops at a real figure. */
				run.forEach(function (pt, at) {
					if (seen <= 12 || at === 0 || at === run.length - 1) {
						dots.push("<circle class=\"plot-dot " + cls + "\" fill=\"currentColor\" r=\""
						          + (run.length === 1 ? "3" : "2.25") + "\" cx=\"" + plotNum(pt[0])
						          + "\" cy=\"" + plotNum(pt[1]) + "\"/>");
					}
				});

				if (run.length > 1) {
					line.push("M" + run.map(function (pt) {
						return plotNum(pt[0]) + " " + plotNum(pt[1]);
					}).join(" L"));

					/* Shaded only where it is a stretch, not a sliver. */
					if (s === areaSeries && run.length >= 4) {
						area.push("M" + plotNum(run[0][0]) + " " + plotNum(bottom) + " L"
						          + run.map(function (pt) {
							return plotNum(pt[0]) + " " + plotNum(pt[1]);
						}).join(" L") + " L" + plotNum(run[run.length - 1][0]) + " " + plotNum(bottom) + " Z");
					}
				}

				run = [];
			}

			if (area.length) {
				html.push("<path class=\"plot-area " + cls + "\" fill=\"currentColor\" d=\"" + area.join(" ")
				          + "\"/>");
			}

			if (bridge.length) {
				html.push("<path class=\"plot-bridge " + cls + "\" fill=\"none\" stroke=\"currentColor\" d=\""
				          + bridge.join(" ") + "\"/>");
			}

			if (line.length) {
				html.push("<path class=\"plot-line " + cls + "\" fill=\"none\" stroke=\"currentColor\" d=\""
				          + line.join(" ") + "\"/>");
			}

			html.push(dots.join(""));
		}

		html.push("<g class=\"plot-hover-layer\"></g>");
		html.push("<rect class=\"plot-brush\" fill=\"currentColor\" stroke=\"currentColor\" x=\"0\" y=\""
		          + plotNum(top) + "\" width=\"0\" height=\"" + plotNum(bottom - top) + "\" visibility=\"hidden\"/>");
		html.push("<rect class=\"plot-hit\" fill=\"transparent\" x=\"" + plotNum(left) + "\" y=\"" + plotNum(top)
		          + "\" width=\"" + plotNum(Math.max(1, right - left)) + "\" height=\""
		          + plotNum(bottom - top) + "\"/>");

		p.svg.setAttribute("viewBox", "0 0 " + width + " " + height);
		p.svg.setAttribute("width", String(width));
		p.svg.setAttribute("height", String(height));
		p.svg.innerHTML = html.join("");
		p.layer = p.svg.querySelector(".plot-hover-layer");
		p.brush = p.svg.querySelector(".plot-brush");
		p.drawnWidth = width;
		plotStats(p);

		if (p.hover >= p.from && p.hover <= p.to) {
			plotHover(p, p.hover);
		} else {
			plotHover(p, -1);
		}
	}

	/* The readout at point @index: a rule, a ring on each line, the figures. */
	function plotHover(p, index) {
		var geo = p.geo;
		var marks = [];
		var rows = [];
		var x;
		var s;

		if (!geo || index < p.from || index > p.to) {
			p.hover = -1;

			if (p.layer) {
				p.layer.innerHTML = "";
			}

			p.tip.hidden = true;
			return;
		}

		p.hover = index;
		x = geo.x(index);

		if (geo.bar) {
			marks.push("<rect class=\"plot-band\" fill=\"currentColor\" x=\"" + plotNum(x - geo.band / 2)
			           + "\" y=\"" + plotNum(geo.top) + "\" width=\"" + plotNum(geo.band) + "\" height=\""
			           + plotNum(geo.bottom - geo.top) + "\"/>");
		} else {
			marks.push("<line class=\"plot-cross\" stroke=\"currentColor\" x1=\"" + plotNum(x) + "\" x2=\""
			           + plotNum(x) + "\" y1=\"" + plotNum(geo.top) + "\" y2=\"" + plotNum(geo.bottom) + "\"/>");
		}

		rows.push("<div class=\"plot-tip-head\">" + plotEsc(p.labels[index]) + "</div>");

		for (s = 0; s < p.values.length; s++) {
			var value = p.values[s][index];
			var side = plotSide(p, s);

			if (p.hidden[s] || (geo.bar && s > 0)) {
				continue;
			}

			if (!geo.bar && plotFinite(value) && geo.scales[side]) {
				marks.push("<circle class=\"plot-ring plot-s" + (s + 1) + "\" stroke=\"currentColor\" r=\"4\" cx=\""
				           + plotNum(x) + "\" cy=\"" + plotNum(plotY(geo, side, value)) + "\"/>");
			}

			rows.push("<div class=\"plot-tip-row\"><span class=\"plot-swatch plot-key-" + (s + 1)
			          + "\"></span><span>" + plotEsc(p.names[s]) + "</span><b>" + plotEsc(p.text[s][index])
			          + "</b></div>");
		}

		p.layer.innerHTML = marks.join("");
		p.tip.innerHTML = rows.join("");
		wireCoins(p.tip);
		p.tip.hidden = false;

		/* Beside the rule, on whichever side has room. */
		var tipWidth = p.tip.offsetWidth;
		var tipLeft = x + 14;

		if (tipLeft + tipWidth > geo.width) {
			tipLeft = Math.max(0, x - 14 - tipWidth);
		}

		p.tip.style.left = Math.round(tipLeft) + "px";
		p.tip.style.top = Math.round(geo.top + 4) + "px";
	}

	/* Low, high, latest and change of the first series shown, over the window. */
	function plotStats(p) {
		var s;
		var i;
		var low = -1;
		var high = -1;
		var first = -1;
		var last = -1;
		var parts = [];
		var change;

		for (s = 0; s < p.values.length; s++) {
			if (!p.hidden[s] && (p.kind !== "bar" || s === 0)) {
				break;
			}
		}

		if (s >= p.values.length) {
			p.stats.innerHTML = "";
			return;
		}

		for (i = p.from; i <= p.to; i++) {
			var v = p.values[s][i];

			if (!plotFinite(v)) {
				continue;
			}

			if (first < 0) {
				first = i;
			}

			last = i;

			if (low < 0 || v < p.values[s][low]) {
				low = i;
			}

			if (high < 0 || v > p.values[s][high]) {
				high = i;
			}
		}

		if (p.from > 0 || p.to < p.n - 1) {
			parts.push("<span>" + plotEsc(p.labels[p.from]) + " – " + plotEsc(p.labels[p.to]) + "</span>");
		}

		if (first < 0) {
			parts.push("<span>" + plotEsc(p.names[s]) + ": nothing in this range</span>");
			p.stats.innerHTML = parts.join("");
			return;
		}

		parts.push("<span>" + plotEsc(p.names[s]) + "</span>");
		parts.push("<span>Low <b>" + plotEsc(p.text[s][low]) + "</b></span>");
		parts.push("<span>High <b>" + plotEsc(p.text[s][high]) + "</b></span>");
		parts.push("<span>Latest <b>" + plotEsc(p.text[s][last]) + "</b></span>");

		if (last > first && p.values[s][first] !== 0) {
			change = (p.values[s][last] - p.values[s][first]) / Math.abs(p.values[s][first]) * 100;
			parts.push("<span>Change <b>" + (change > 0 ? "+" : change < 0 ? "−" : "")
			           + Math.abs(change).toFixed(1) + "%</b></span>");
		}

		p.stats.innerHTML = parts.join("");
		wireCoins(p.stats);
	}

	function plotZoom(p, from, to) {
		var least = p.kind === "bar" ? 0 : 2;

		from = Math.max(0, Math.min(from, p.n - 1));
		to = Math.max(0, Math.min(to, p.n - 1));

		if (to - from < least) {
			var middle = Math.round((from + to) / 2);

			from = Math.max(0, middle - 1);
			to = Math.min(p.n - 1, from + Math.max(least, 1));
		}

		p.from = from;
		p.to = to;
		p.reset.hidden = from === 0 && to === p.n - 1;
		plotDraw(p);
	}

	function plotIndex(p, clientX) {
		var geo = p.geo;
		var rect = p.svg.getBoundingClientRect();
		var x = clientX - rect.left;
		var count = p.to - p.from;
		var offset;

		if (!geo) {
			return -1;
		}

		offset = geo.bar
			? Math.floor((x - geo.left) / geo.band)
			: (count > 0 ? Math.round((x - geo.left) / (geo.right - geo.left) * count) : 0);
		return Math.max(p.from, Math.min(p.to, p.from + offset));
	}

	/* Whether any series shown has a figure at @index. */
	function plotHasData(p, index) {
		var s;

		for (s = 0; s < p.values.length; s++) {
			if (!p.hidden[s] && (p.kind !== "bar" || s === 0) && plotFinite(p.values[s][index])) {
				return true;
			}
		}

		return false;
	}

	/*
	 * The point nearest @index that has a figure, in the window: hovering
	 * an hour nothing was seen in reads the nearest hour something was.
	 * @direction 1 or -1 looks only that way (the arrow keys), keeping
	 * @index when there is nothing further.
	 */
	function plotSnap(p, index, direction) {
		var step;

		if (index < 0) {
			return index;
		}

		if (direction) {
			for (step = index; step >= p.from && step <= p.to; step += direction) {
				if (plotHasData(p, step)) {
					return step;
				}
			}

			return Math.max(p.from, Math.min(p.to, index - direction));
		}

		for (step = 0; step <= p.to - p.from; step++) {
			if (index - step >= p.from && plotHasData(p, index - step)) {
				return index - step;
			}

			if (index + step <= p.to && plotHasData(p, index + step)) {
				return index + step;
			}
		}

		return index;
	}

	function plotCsv(p) {
		var lines = [];
		var quote = function (text) {
			return /[",\n]/.test(text) ? "\"" + String(text).replace(/"/g, "\"\"") + "\"" : text;
		};
		var link = document.createElement("a");
		var i;

		lines.push(["Point"].concat(p.names).map(quote).join(","));

		for (i = 0; i < p.n; i++) {
			lines.push([p.labels[i]].concat(p.text.map(function (column) {
				return column[i];
			})).map(quote).join(","));
		}

		link.href = URL.createObjectURL(new Blob([lines.join("\n") + "\n"], { type: "text/csv" }));
		link.download = (p.title.replace(/[^A-Za-z0-9]+/g, "-").replace(/^-|-$/g, "").toLowerCase() || "chart")
			+ ".csv";
		document.body.appendChild(link);
		link.click();
		link.remove();
		window.setTimeout(function () {
			URL.revokeObjectURL(link.href);
		}, 1000);
	}

	/* Puts the drawing, its controls and their wiring into @p's figure. */
	function plotBuild(p) {
		var figure = p.figure;
		var controls = document.createElement("div");
		var legend = document.createElement("div");
		var tools = document.createElement("div");
		var tableButton;
		var s;

		p.holder = document.createElement("div");
		p.holder.className = "plot";
		p.holder.tabIndex = 0;
		p.holder.setAttribute("role", "group");
		p.holder.setAttribute("aria-label", p.title + ". Left and right arrows read each point; "
		                      + "drag across the chart, or press + and -, to zoom; 0 shows it all.");
		p.svg = document.createElementNS(PLOT_NS, "svg");
		p.svg.setAttribute("class", "plot-svg");
		p.svg.setAttribute("aria-hidden", "true");
		p.svg.setAttribute("focusable", "false");
		p.tip = document.createElement("div");
		p.tip.className = "plot-tip";
		p.tip.hidden = true;
		p.holder.appendChild(p.svg);
		p.holder.appendChild(p.tip);

		controls.className = "plot-controls";
		legend.className = "plot-legend";
		tools.className = "plot-tools";
		p.stats = document.createElement("div");
		p.stats.className = "plot-stats";

		for (s = 0; p.kind !== "bar" && s < p.values.length; s++) {
			(function (series) {
				var key = document.createElement("button");

				key.type = "button";
				key.className = "plot-key plot-key-" + (series + 1);
				key.textContent = p.names[series] + (p.secondary[series] ? " (right)" : "");
				key.setAttribute("aria-pressed", "true");
				key.title = "Show or hide " + p.names[series];
				key.addEventListener("click", function () {
					var shown = p.hidden.filter(function (hidden) {
						return !hidden;
					}).length;

					/* One line always stays: an empty chart answers nothing. */
					if (!p.hidden[series] && shown <= 1) {
						return;
					}

					p.hidden[series] = !p.hidden[series];
					key.setAttribute("aria-pressed", p.hidden[series] ? "false" : "true");
					plotDraw(p);
				});
				legend.appendChild(key);
			}(s));
		}

		p.reset = plotButton("Reset zoom", function () {
			plotZoom(p, 0, p.n - 1);
		});
		p.reset.hidden = true;
		tableButton = plotButton("Table", function () {
			var open = p.table.classList.toggle("visually-hidden") === false;

			tableButton.setAttribute("aria-expanded", open ? "true" : "false");
		});
		tableButton.setAttribute("aria-expanded", "false");
		tools.appendChild(p.reset);
		tools.appendChild(tableButton);
		tools.appendChild(plotButton("CSV", function () {
			plotCsv(p);
		}));

		controls.appendChild(legend);
		controls.appendChild(p.stats);
		controls.appendChild(tools);
		figure.insertBefore(p.holder, figure.firstChild);
		figure.insertBefore(controls, p.holder.nextSibling);
		figure.classList.add("plot-on");

		p.svg.addEventListener("pointermove", function (event) {
			var index = plotIndex(p, event.clientX);

			if (p.drag) {
				var a = Math.min(p.drag.x, event.clientX) - p.svg.getBoundingClientRect().left;
				var b = Math.max(p.drag.x, event.clientX) - p.svg.getBoundingClientRect().left;

				a = Math.max(a, p.geo.left);
				b = Math.min(b, p.geo.right);
				p.brush.setAttribute("x", plotNum(a));
				p.brush.setAttribute("width", plotNum(Math.max(0, b - a)));
				p.brush.setAttribute("visibility", Math.abs(event.clientX - p.drag.x) > 6 ? "visible" : "hidden");
			}

			plotHover(p, plotSnap(p, index, 0));
		});
		p.svg.addEventListener("pointerleave", function () {
			if (!p.drag) {
				plotHover(p, -1);
			}
		});
		p.svg.addEventListener("pointerdown", function (event) {
			if (event.button !== 0 || p.n < 3) {
				return;
			}

			p.drag = { x: event.clientX, index: plotIndex(p, event.clientX) };

			if (p.svg.setPointerCapture) {
				p.svg.setPointerCapture(event.pointerId);
			}
		});

		var endDrag = function (event) {
			var drag = p.drag;
			var index;

			p.drag = null;

			if (!drag) {
				return;
			}

			p.brush.setAttribute("visibility", "hidden");
			index = plotIndex(p, event.clientX);

			if (Math.abs(event.clientX - drag.x) > 6 && index !== drag.index) {
				plotZoom(p, Math.min(index, drag.index), Math.max(index, drag.index));
			} else {
				plotHover(p, plotSnap(p, index, 0));
			}
		};

		p.svg.addEventListener("pointerup", endDrag);
		p.svg.addEventListener("pointercancel", function () {
			p.drag = null;
			p.brush.setAttribute("visibility", "hidden");
		});
		p.svg.addEventListener("dblclick", function () {
			plotZoom(p, 0, p.n - 1);
		});

		p.holder.addEventListener("keydown", function (event) {
			var at = p.hover >= 0 ? p.hover : p.to;
			var span = p.to - p.from;
			var handled = true;

			switch (event.key) {
			case "ArrowLeft":
				plotHover(p, plotSnap(p, p.hover < 0 ? p.to : p.hover - 1, -1));
				break;
			case "ArrowRight":
				plotHover(p, plotSnap(p, p.hover < 0 ? p.from : p.hover + 1, 1));
				break;
			case "Home":
				plotHover(p, plotSnap(p, p.from, 1));
				break;
			case "End":
				plotHover(p, plotSnap(p, p.to, -1));
				break;
			case "+":
			case "=":
				plotZoom(p, at - Math.floor(span / 4), at + Math.ceil(span / 4));
				break;
			case "-":
				plotZoom(p, p.from - Math.ceil(span / 2), p.to + Math.ceil(span / 2));
				break;
			case "0":
				plotZoom(p, 0, p.n - 1);
				break;
			case "Escape":
				plotHover(p, -1);
				break;
			default:
				handled = false;
			}

			if (handled) {
				event.preventDefault();
				event.stopPropagation();
			}
		});
		p.holder.addEventListener("blur", function () {
			plotHover(p, -1);
		});

		if (window.ResizeObserver) {
			new ResizeObserver(function () {
				if (p.holder.clientWidth && p.holder.clientWidth !== p.drawnWidth) {
					window.requestAnimationFrame(function () {
						plotDraw(p);
					});
				}
			}).observe(p.holder);
		} else {
			window.addEventListener("resize", function () {
				plotDraw(p);
			});
		}
	}

	/* Every chart under @root not yet redrawn. */
	/*
	 * Coins. A currency kept in denominations -- WoW's gold, silver and
	 * copper -- is written "12g 5s 30c" by the server, as plain text. The
	 * page carries those currencies' suffixes (script#venture-coins), so
	 * the text can be found exactly: a run of counts, each followed by
	 * one of a currency's suffixes in its order, largest first. Each
	 * count and its suffix is wrapped in a span for its rank (coin-1 is
	 * the largest), which the stylesheet draws in that coin's metal, and
	 * the whole amount in one that never breaks across lines. The text
	 * itself is unchanged, so sorting, filtering and copying read it as
	 * before.
	 */
	var coinTable = null;

	function coinRead() {
		var node;

		if (coinTable !== null) {
			return coinTable;
		}

		coinTable = false;
		node = document.getElementById("venture-coins");

		if (node) {
			try {
				coinTable = JSON.parse(node.textContent) || false;
			} catch (error) {
				coinTable = false;
			}
		}

		return coinTable;
	}

	function coinEscape(text) {
		return text.replace(/[.*+?^${}()|[\]\\\/-]/g, "\\$&");
	}

	var coinPatterns = null;

	/* One pattern per currency: every non-empty, in-order selection of
	 * its coins, separated by single spaces, with an optional sign. Not
	 * inside a longer word or number, so "7s" in "7sec" is left alone. */
	function coinPatternList() {
		var table = coinRead();
		var code;

		if (coinPatterns !== null) {
			return coinPatterns;
		}

		coinPatterns = [];

		if (!table) {
			return coinPatterns;
		}

		for (code in table) {
			if (Object.prototype.hasOwnProperty.call(table, code) && table[code].length) {
				var units = table[code];
				var count = "(?:\\d{1,3}(?:,\\d{3})+|\\d+)";
				var alternatives = [];
				var i;
				var j;

				for (i = 0; i < units.length; i++) {
					var tail = count + coinEscape(units[i][0]);

					for (j = i + 1; j < units.length; j++) {
						tail += "(?: " + count + coinEscape(units[j][0]) + ")?";
					}

					alternatives.push(tail);
				}

				coinPatterns.push({
					units: units,
					re: new RegExp("(^|[^\\w.,\\-])(-?(?:" + alternatives.join("|") + "))(?![\\w%])", "g")
				});
			}
		}

		return coinPatterns;
	}

	function coinSpan(text, units) {
		var wrap = document.createElement("span");
		var parts = text.split(" ");
		var i;

		wrap.className = "coins";

		if (parts[0].charAt(0) === "-") {
			wrap.classList.add("coins-negative");
		}

		for (i = 0; i < parts.length; i++) {
			var part = parts[i];
			var rank = 0;
			var k;

			for (k = 0; k < units.length; k++) {
				var suffix = units[k][0];

				if (part.length > suffix.length
				    && part.slice(-suffix.length).toLowerCase() === suffix.toLowerCase()
				    && /\d$/.test(part.slice(0, -suffix.length))) {
					rank = k + 1;
					break;
				}
			}

			if (i > 0) {
				wrap.appendChild(document.createTextNode(" "));
			}

			if (rank) {
				var coin = document.createElement("span");
				var mark = document.createElement("span");
				var suffixText = units[rank - 1][0];

				coin.className = "coin coin-" + Math.min(rank, 3);
				coin.appendChild(document.createTextNode(part.slice(0, -suffixText.length)));
				mark.className = "coin-mark";
				mark.textContent = part.slice(-suffixText.length);
				coin.appendChild(mark);
				wrap.appendChild(coin);
			} else {
				wrap.appendChild(document.createTextNode(part));
			}
		}

		return wrap;
	}

	var coinSkip = /^(script|style|textarea|input|select|option|code|pre|svg|title|noscript)$/i;

	function wireCoins(root) {
		var patterns = coinPatternList();
		var walker;
		var nodes = [];
		var node;
		var i;

		if (!patterns.length || !document.createTreeWalker) {
			return;
		}

		root = root && root.nodeType === 1 ? root : document.body;

		if (!root) {
			return;
		}

		walker = document.createTreeWalker(root, 4, {
			acceptNode: function (text) {
				var parent = text.parentNode;

				if (!/\d/.test(text.nodeValue)) {
					return 2;
				}

				for (; parent && parent !== root.parentNode; parent = parent.parentNode) {
					if (parent.nodeType === 1 && (coinSkip.test(parent.nodeName)
					    || parent.isContentEditable
					    || (parent.classList && (parent.classList.contains("coins")
					        || parent.classList.contains("no-coins"))))) {
						return 2;
					}
				}

				return 1;
			}
		});

		while ((node = walker.nextNode())) {
			nodes.push(node);
		}

		for (i = 0; i < nodes.length; i++) {
			coinReplace(nodes[i], patterns);
		}
	}

	function coinReplace(text, patterns) {
		var value = text.nodeValue;
		var found = [];
		var p;
		var m;

		for (p = 0; p < patterns.length; p++) {
			patterns[p].re.lastIndex = 0;

			while ((m = patterns[p].re.exec(value))) {
				var start = m.index + m[1].length;

				found.push({ start: start, end: start + m[2].length, units: patterns[p].units });

				/* The leading character belongs to no match: let the
				 * next search start on it. */
				patterns[p].re.lastIndex = start + m[2].length;
			}
		}

		if (!found.length) {
			return;
		}

		found.sort(function (a, b) { return a.start - b.start; });

		var fragment = document.createDocumentFragment();
		var at = 0;
		var i;

		for (i = 0; i < found.length; i++) {
			if (found[i].start < at) {
				continue;
			}

			if (found[i].start > at) {
				fragment.appendChild(document.createTextNode(value.slice(at, found[i].start)));
			}

			fragment.appendChild(coinSpan(value.slice(found[i].start, found[i].end), found[i].units));
			at = found[i].end;
		}

		if (at < value.length) {
			fragment.appendChild(document.createTextNode(value.slice(at)));
		}

		text.parentNode.replaceChild(fragment, text);
	}

	/* An amount in minor units as coins, largest first, zero coins left
	 * out: 12345 copper is "1g 23s 45c". */
	function coinFormat(units, minor) {
		var negative = minor < 0;
		var rest = Math.round(Math.abs(minor));
		var parts = [];
		var i;

		for (i = 0; i < units.length; i++) {
			var n = Math.floor(rest / units[i][1]);

			rest -= n * units[i][1];

			if (n) {
				parts.push((i === 0 ? n.toLocaleString("en-US") : String(n)) + units[i][0]);
			}
		}

		if (!parts.length) {
			parts.push("0" + units[units.length - 1][0]);
		}

		return (negative ? "-" : "") + parts.join(" ");
	}

	function wirePlots(root) {
		var scripts = (root || document).querySelectorAll("script[data-plot]");
		var i;

		for (i = 0; i < scripts.length; i++) {
			var script = scripts[i];
			var figure = script.parentNode;
			var p;

			if (script.ventureWired || !figure || figure.nodeName.toLowerCase() !== "figure") {
				continue;
			}

			script.ventureWired = true;
			p = plotRead(figure, script);

			if (p) {
				plotBuild(p);
				plotDraw(p);
			}
		}
	}

	/* Tables and charts arrive after the page too -- an htmx swap, a
	 * streamed chat answer, a modal -- so new ones are wired as they
	 * appear. */
	function watchTables() {
		var pending = false;

		wireSortableTables(document);
		wirePlots(document);
		wireCoins(document.body);

		/* Back and forward over orders swapped in above: the address
		 * changed and the table must follow it. */
		window.addEventListener("popstate", function (event) {
			var table = document.querySelector("table[data-server-sort]");

			if (event.state && event.state.ventureSort && table) {
				swapServerTable(table, window.location.href, false, -1);
			}
		});

		if (!window.MutationObserver) {
			document.addEventListener("htmx:afterSwap", function (event) {
				wireSortableTables(event.target);
				wirePlots(event.target);
				wireCoins(event.target);
			});
			return;
		}

		new MutationObserver(function (records) {
			var i;

			if (pending) {
				return;
			}

			/* A chart's readout redraws on every pointer move; that is
			 * no new table or chart to look for. */
			for (i = 0; i < records.length; i++) {
				if (!records[i].target.closest || !records[i].target.closest(".plot")) {
					break;
				}
			}

			if (records.length && i === records.length) {
				return;
			}

			pending = true;
			window.requestAnimationFrame(function () {
				pending = false;
				wireSortableTables(document);
				wirePlots(document);
				wireCoins(document.body);
			});
		}).observe(document.body, { childList: true, subtree: true });
	}

	if (document.readyState === "loading") {
		document.addEventListener("DOMContentLoaded", watchTables);
	} else {
		watchTables();
	}

	/*
	 * Action forms: a form with a select[name="action"] shows only the
	 * groups marked data-actions="a b" for the chosen action, and disables
	 * the rest so they are not posted. Without script every group shows and
	 * the server ignores fields an action does not read.
	 */
	function syncActionGroups(form) {
		var select = form.querySelector('select[name="action"]');
		if (!select) return;
		form.querySelectorAll("[data-actions]").forEach(function (group) {
			var on = group.getAttribute("data-actions").split(" ").indexOf(select.value) >= 0;
			group.hidden = !on;
			group.querySelectorAll("input, select, textarea").forEach(function (el) {
				el.disabled = !on;
			});
		});
	}

	function syncAllActionGroups(root) {
		(root || document).querySelectorAll("form").forEach(function (form) {
			if (form.querySelector("[data-actions]")) syncActionGroups(form);
		});
	}

	document.addEventListener("change", function (event) {
		var target = event.target;
		if (target.matches && target.matches('select[name="action"]') && target.form)
			syncActionGroups(target.form);
		/* A file picker beside a text box reads the file into it, so a
		 * statement is chosen rather than pasted. */
		if (target.matches && target.matches("input[type=file][data-fill]") && target.files && target.files[0]) {
			var box = target.form && target.form.elements[target.getAttribute("data-fill")];
			var reader = new FileReader();
			reader.onload = function () { if (box) box.value = reader.result; };
			reader.readAsText(target.files[0]);
		}
	});
	document.addEventListener("htmx:load", function (event) { syncAllActionGroups(event.target); });
	if (document.readyState === "loading") {
		document.addEventListener("DOMContentLoaded", function () { syncAllActionGroups(document); });
	} else {
		syncAllActionGroups(document);
	}

	window.venture = {
		toast: toast,
		openModal: openModal,
		openPalette: openPalette,
		setTheme: setTheme,
		togglePanel: togglePanel,
		scrollChatToBottom: scrollChatToBottom,
		/* The table sorter's pieces, for tests/table-sort.cjs. */
		tables: {
			figure: cellNumber,
			refusal: sortRefusal,
			sortBy: sortTableBy
		}
	};

	if (document.readyState === "loading") {
		document.addEventListener("DOMContentLoaded", init);
	} else {
		init();
	}
}(window, document));
