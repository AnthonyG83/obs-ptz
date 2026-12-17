# Phone page API

The "Use my phone" button in the Camera colour dock starts a small web
server inside OBS (off by default). The phone page (`data/phone/index.html`,
`app.js`, `app.css`) talks to it with JSON over plain HTTP on the local
network. The phone and the dock drive the SAME wizard: either can press any
button, and both always show the same step.

The server sends every text already translated, so the page needs no
translations of its own. Show the strings as plain text (never as HTML).

Server code: `src/phone/phone-server.*` (HTTP), `src/phone/phone-pairing.*`
(codes, tokens, rate limits), `src/phone/phone-bridge.*` (state and actions,
on the OBS UI thread).

## Pairing

- The QR code holds `http://<ip>:<port>/?pair=<code>`, where `<code>` is a
  one-time random code (128 bit, base64url, 22 characters).
- `GET /?pair=<code>` from a phone that is already paired just redirects
  to `/` (a spent code never uses up tries); `POST /api/pair` from a
  paired phone answers `200 {"ok": true}`.
- `GET /?pair=<code>`: when the code is right, the server sets the cookie
  and answers `303 See Other` with `Location: /` (so the code leaves the
  address bar and the history). A spent or wrong code gives the normal page
  (which then shows the PIN form, see below).
- The dock also shows a 6-digit PIN under the QR code for typing the address
  `http://<ip>:<port>` by hand. The page then posts the PIN:
  `POST /api/pair` with `{"pin": "123456"}` (or `{"code": "<code>"}`).
  - `200 {"ok": true}` plus the cookie.
  - `403 {"ok": false, "error": "wrong", "message": "<text>"}` wrong or
    already used PIN.
  - `429 {"ok": false, "error": "locked", "message": "<text>"}` too many
    tries (5 a minute per phone; after 20 wrong tries in all, pairing stops
    until a new code is shown on the computer).
  - `409 {"ok": false, "error": "full", "message": "<text>"}` three phones
    are already paired.
- Code and PIN are spent once used; the dock then shows a new code and PIN
  for the next phone (at most 3 phones).
- The cookie is `ptzphone=<token>; HttpOnly; SameSite=Strict; Path=/;
  Max-Age=43200` (12 hours). The page never sees the token. "Forget phones"
  on the computer, Stop, closing OBS or 12 hours end it.

## Common rules

- Every `/api/*` call except `/api/texts` and `/api/pair` needs the cookie.
  Without a valid one: `401 {"ok": false, "error": "not_paired",
  "message": "<text>"}` -> show the PIN form.
- Use relative URLs (`/api/state`) and `fetch(..., {credentials:
  "same-origin"})`. Requests with a Host header other than the computer's
  address, or with an Origin header from another site, get `403`. No CORS.
- POST bodies are JSON (`Content-Type: application/json`), at most 4 KB.
- Every reply has `Cache-Control: no-store`.
- `503 {"ok": false, "error": "busy", "message": "<text>"}`: OBS did not
  answer in time (try again).
- The server stops when the operator presses Stop, closes OBS, or after
  30 minutes without anything happening. The page then cannot connect:
  show the "disconnected" text and keep retrying every 2-3 s.

## GET /api/texts (no cookie needed)

Texts for the page frame, the PIN form and the disconnected state:

```json
{
  "ok": true,
  "paired": false,
  "text": {
    "title": "Camera colour",
    "disconnected": "Disconnected — reconnecting…",
    "pinTitle": "Type the number shown on the computer",
    "pinButton": "Connect",
    "pinHelp": "Or scan the code on the computer again.",
    "cancel": "Cancel",
    "confirmTitle": "Are you sure?",
    "preview": "Camera picture",
    "cornersOnPc": "Drag the corners on the computer, then press Read the card there. Or look for the card again.",
    "stopped": "The phone page was turned off on the computer."
  }
}
```

## GET /api/state?since=&lt;rev&gt;

Long poll. Without `since`, or when `since` differs from the current `rev`,
the answer comes at once. When `since` equals the current `rev` the server
waits until something changes, at most 25 s, then answers with the
(possibly unchanged) state. Loop: `since = state.rev` and ask again.
Only one waiting request per paired phone: a newer one answers the older
one at once (abort the old request when starting a new loop).
`rev` also goes up when only `previewRev` changed (about twice a second
while a new camera picture is ready).

```json
{
  "ok": true,
  "rev": 42,
  "page": "suggest",
  "camera": "Hall camera",
  "shot": "Pulpit",
  "title": "Hall camera - Pulpit",
  "onAir": true,
  "live": "This camera is on air. Camera changes will be seen.",
  "heading": "Fix the camera first",
  "message": "Step 1 of 3",
  "hint": "",
  "error": "",
  "notice": "",
  "busy": false,
  "grade": "",
  "gradeKey": "",
  "gradeText": "",
  "summary": "",
  "tip": null,
  "card": {
    "text": "The picture is a bit dark. Open the iris.",
    "change": "Iris: F4 → F2.8",
    "steps": [],
    "byHand": "",
    "canApply": true
  },
  "outcome": { "text": "Better ✓", "tone": "better" },
  "detect": "none",
  "detectText": "",
  "progress": { "step": 1, "total": 3 },
  "needsLiveConfirm": true,
  "buttons": { "apply": true, "skip": true, "undo_all": false, "back": true },
  "labels": { "apply": "Apply", "skip": "Skip", "undo_all": "Undo all", "back": "Start over" },
  "order": ["apply", "skip", "undo_all", "back"],
  "primary": "apply",
  "cameras": [],
  "shots": [],
  "preview": false,
  "previewRev": 7
}
```

Fields:

| Field | Meaning |
|---|---|
| `rev` | Number that goes up whenever anything below changes. |
| `page` | `pick`, `hold`, `corners`, `working`, `result`, `saved`, `suggest`, or `none` (no camera colour dock). |
| `camera`, `shot` | Names of the camera and shot being calibrated (on `pick`: the ones chosen). |
| `title` | "camera - shot" heading, may be empty. |
| `onAir` | The camera is in the program scene, or OBS is streaming/recording. |
| `live` | Banner text for that (empty = no banner). |
| `heading` | Big text of the step: `pick` "Calibrate <camera> - <shot>", `hold` "Hold the colour card…", `corners` the drag-the-corners line, `working` the busy text, `result` the accuracy line "Before: Good", `saved` "Done. … now uses this colour fix", `suggest` "Fix the camera first". |
| `message` | Status text under it: `hold` "Looking for the colour card…" / "Found it – hold it still" (same as `detectText`), `working` the busy text again, `result` the same accuracy line, `saved` the check result or the check hint, `suggest` "Step n of m", `pick` "no camera" text. Empty on `corners` (show `texts.cornersOnPc` there). |
| `hint` | Gentle extra hint (yellow box), may be empty. On `hold`, when the card is not found for a while, it ends with "Or place the corners yourself on the computer." |
| `error` | Error text (red box), may be empty. |
| `notice` | Information box (e.g. after Undo all), may be empty. |
| `busy` | Something is running: show a spinner; only `cancel` may be offered. |
| `grade` | Translated accuracy word "Excellent" / "Good" / "Needs work" (empty when there is no result). |
| `gradeKey` | `excellent`, `good`, `needs_work` or empty, for colouring. |
| `gradeText` | Full line: "Before: Good" or "With the fix: Excellent". |
| `summary` | `result`: the sentence under the grade ("Found 2 things to fix on the camera."); `suggest`: "Camera is set. Now add a final colour touch-up?" when offered. |
| `tip` | Result page tip card `{ "text", "count" }` (`count` like "Tip 1 of 3", may be empty) or `null`. |
| `card` | Suggestion card or `null`: `text` sentence, `change` "Iris: F4 → F2.8" (may contain `\n`, may be empty), `steps` list of numbered by-hand steps, `byHand` line above the steps, `canApply` (the Apply button is offered). |
| `outcome` | What the last change did, or `null`: `text`, `tone` `better` / `worse` / `neutral`. |
| `detect` | `looking`, `found`, `hold_still` (found but moving) or `none` (not searching). |
| `detectText` | Translated text for `detect`. |
| `progress` | `{ "step", "total" }` ("Step n of m") or `null`. |
| `needsLiveConfirm` | Apply / Undo / Undo all will ask the on-air question (the server returns `confirm` for them, see below). |
| `buttons` | Map action name -> enabled, for the buttons shown now. A button not in the map is hidden. Its keys are written in display order (as on the dock). |
| `labels` | Map action name -> translated button text (the dock's own button text). |
| `order` | The same action names as `buttons`, in display order (use this when in doubt). |
| `primary` | The action to style as the main button (may be empty). |
| `cameras` | On `pick`: `[{ "name": "Hall camera", "selected": true }]`. Empty elsewhere. |
| `shots` | On `pick`: `[{ "id": 3, "name": "Pulpit", "selected": true }]`; id `-1` = "All shots". Empty elsewhere. |
| `preview` | A camera picture is available at `/api/preview.jpg`. |
| `previewRev` | Changes when a newer picture is available (use `/api/preview.jpg?r=<previewRev>`). |

## POST /api/action

Body: `{"action": "<name>", ...}`. Reply: `{"ok": true, "rev": 43}` once
the action was carried out (the next `/api/state` shows the result), or
`{"ok": false, "error": "<code>", "message": "<text>"}`.

| Action | Where | Does |
|---|---|---|
| `choose_camera` | pick | `{"camera": "<name>", "shot": <id>}`; either may be left out. |
| `start` | pick | Start (sends the camera to the shot first). |
| `retry` | hold, corners, result | Look for the card again / take a new picture. |
| `back` | hold, corners, result, saved, suggest | Back / Start over / Calibrate another. |
| `cancel` | working | Stop the running step (when `buttons.cancel` is there). |
| `next` | result | Next tip. |
| `fix_camera` | result | Fix the camera (suggestions). |
| `fix_colour` | result | Fix the colour (shows the corrected result). |
| `save_shot`, `save_all` | result | Save for this shot / for all shots. |
| `verify` | saved | Check it. |
| `apply`, `skip`, `check_again` | suggest | The card's buttons. |
| `undo`, `undo_all` | suggest | Undo the last change / Undo all. |
| `continue_colour` | suggest | Camera is set: colour touch-up. |
| `leave_camera` | suggest | Leave the camera as it is (touch-up). |
| `confirm_live` | any | Repeats the last action that asked the on-air question, now confirmed. |

Error codes: `not_now` (the button is not offered in this step; refresh the
state), `answer_on_pc` (a question is open on the computer; nothing was
done, show `message`), `unknown_action`, `bad_request`, `busy` (see above),
`confirm` (see below).

### Questions (confirmations)

Some actions need a yes first (camera on air, older colour fix found,
camera changes to keep or put back, moving a camera that is on air). The
reply is then:

```json
{
  "ok": false,
  "error": "confirm",
  "confirm": {
    "id": "onair",
    "title": "You're on air",
    "text": "This camera is on air. The change will be seen…",
    "choices": [ { "value": "yes", "label": "Change it now", "primary": true } ],
    "cancel": "Cancel"
  }
}
```

Show the question with one button per choice plus the cancel button. On a
choice, send the SAME action again with the answers so far added:
`{"action": "apply", "confirm": {"onair": "yes"}}`. A further question may
follow (e.g. `leave` then `onair`): keep adding answers
(`{"confirm": {"leave": "put_back", "onair": "yes"}}`). Cancel: do nothing.
Question ids: `onair` (yes), `move` (yes), `save_onair` (yes), `older`
(yes), `leave` (`put_back` / `keep`).

`confirm_live` is the same as re-sending the last action that got the
`onair` question with `{"confirm": {"onair": "yes"}}` (valid for 60 s).

## GET /api/preview.jpg

The newest camera picture as seen by the calibration (before the fix), at
most 640 px wide, with the found card outline drawn, about 2 pictures a
second at most. `Content-Type: image/jpeg` (falls back to `image/png` if
the computer cannot make JPEGs). `404` when there is no picture
(`preview` false). Add `?r=<previewRev>` so the browser does not reuse an
old one.

## Static files

`/`, `/index.html`, `/app.js`, `/app.css` are served from `data/phone/`
without a cookie (they hold no data), with `Cache-Control: no-store`.
Nothing else is served.

Every reply carries `Content-Security-Policy: default-src 'self';
img-src 'self' data: blob:; style-src 'self' 'unsafe-inline'; script-src
'self'; connect-src 'self'; frame-ancestors 'none'; base-uri 'none';
form-action 'self'`, so the page must not use inline `<script>` or `on…=`
attributes (inline styles are fine), and loads nothing from other sites.
