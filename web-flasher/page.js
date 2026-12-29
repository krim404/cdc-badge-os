// The web flasher page: leads through connect, restart, install and done with
// one view at a time, and installs languages.

import { isValidPin, PORT_BUSY, ShellError } from "./badge-shell.js";
import { enterBootloader, grantedPort, isBadgePort, isBootloaderPort, losesFiles, requestBadgePort } from "./bootloader.js";
import { downloadVerified, installLanguages, isValidCode } from "./lang-install.js";
import { leaveBootloader } from "./rom-reset.js";

const INSTALL_DIALOG = "./vendor/esp-web-tools-10.5.2/install-dialog-ChRWE6GU.js";
const PIN_FORMAT = "A badge PIN has 4 to 8 digits.";
const NO_PORT = "No device picked. Connect the badge and choose it in the list.";

const $ = (id) => document.getElementById(id);

/** Views of the flow: progress step, and title, text and key line of the drawn badge. */
const VIEWS = {
  connect: { step: 0, screen: ["CDC Badge", "Connect me\nover USB", ""] },
  unlock: { step: 1, screen: ["Update", "Enter the PIN\non the computer", ""] },
  question: { step: 1, screen: ["Bootloader", "Restart into\ndownload mode?", "[Y] Yes  [N] No"], ask: true },
  install: { step: 2, screen: ["Bootloader", "Ready for the\nnew firmware", ""] },
  done: { step: 3, screen: ["CDC Badge", "Starting...\nplease wait", ""] },
  android: { step: 2, screen: ["CDC Badge", "FLASH + RESET\non the back", ""] },
  unsupported: { step: 0, screen: ["CDC Badge", "Wrong browser", ""] },
};

let release = null;
// Whether the badge told its version, so the file warning was shown or not needed.
let versionKnown = false;

const say = (box, text) => { box.textContent = text; };
const errorText = (e) => (e instanceof ShellError ? e.message : `The connection to the badge was lost: ${e.message}`);

function show(name, focus = true) {
  const { step, screen, ask } = VIEWS[name];
  for (const view of document.querySelectorAll("[data-view]")) view.hidden = view.dataset.view !== name;
  document.querySelectorAll(".progress li").forEach((li, i) => {
    li.classList.toggle("past", i < step);
    if (i === step) li.setAttribute("aria-current", "step");
    else li.removeAttribute("aria-current");
  });
  [$("screen-title").textContent, $("screen-text").textContent, $("screen-keys").textContent] = screen;
  $("badge").classList.toggle("ask", Boolean(ask));
  say($("status"), "");
  say($("error"), "");
  if (focus) document.querySelector(`[data-view="${name}"] h2`).focus();
}

function fail(view, message) {
  show(view);
  say($("error"), message);
}

/** The port the user picks, or null when the list was closed without a choice. */
async function pickPort(isWanted) {
  return await grantedPort(isWanted) ?? await requestBadgePort().catch(() => null);
}

/** Asks for the PIN, and first for copied files if needed; null when cancelled. */
function askPin(version) {
  versionKnown = version !== null;
  const loses = losesFiles(version);
  show("unlock");
  const target = release ?? "the new firmware";
  $("unlock-heading").textContent = !version ? `Install ${target}`
    : version === release ? `${version} is on this badge already` : `Update ${version} to ${target}`;
  $("files-note").hidden = !loses;
  $("copied").checked = false;
  $("unlock-go").disabled = loses;
  $("copied").onchange = () => { $("unlock-go").disabled = !$("copied").checked; };
  return new Promise((resolve) => {
    $("unlock-stop").onclick = () => resolve(null);
    $("unlock").onsubmit = (event) => {
      event.preventDefault();
      const pin = $("pin").value;
      if ($("unlock-go").disabled) return;
      if (pin && !isValidPin(pin)) {
        say($("error"), PIN_FORMAT);
        $("pin").focus();
        return;
      }
      $("pin").value = "";
      say($("error"), "");
      say($("status"), "Talking to the badge...");
      $("unlock-go").disabled = true;
      resolve(pin);
    };
  }).finally(() => { $("pin").value = ""; });
}

async function onConnect() {
  $("connect").disabled = true;
  say($("error"), "");
  try {
    const port = await requestBadgePort().catch(() => null);
    if (!port) return say($("error"), NO_PORT);
    if (isBootloaderPort(port)) {
      versionKnown = false;
      return showInstall();
    }
    say($("status"), "Reading the version of the badge...");
    const restarted = await enterBootloader(port, { onVersion: askPin, onQuestion: () => show("question") });
    if (restarted) showInstall();
    else show("connect");
  } catch (e) {
    fail("connect", errorText(e));
  } finally {
    $("connect").disabled = false;
  }
}

function showInstall() {
  show("install");
  $("unknown-note").hidden = versionKnown;
}

/** Opens the esp-web-tools dialog on a port allowed before or picked now. */
async function onInstall() {
  $("install").disabled = true;
  say($("error"), "");
  try {
    const port = await pickPort(isBootloaderPort);
    if (!port) throw new ShellError(NO_PORT);
    if (isBadgePort(port)) return fail("connect", "The badge runs again. Connect it once more.");
    await import(INSTALL_DIALOG);
    try {
      await port.open({ baudRate: 115200, bufferSize: 8192 });
    } catch {
      throw new ShellError(PORT_BUSY);
    }
    const dialog = document.createElement("ewt-install-dialog");
    dialog.port = port;
    dialog.manifestPath = "manifest.json";
    dialog.addEventListener("closed", () => {
      port.close().catch(() => { /* The port is already closed. */ });
      show("done");
    }, { once: true });
    document.body.append(dialog);
  } catch (e) {
    say($("error"), e instanceof ShellError ? e.message : `The installer did not start: ${e.message}`);
  } finally {
    $("install").disabled = false;
  }
}

/** Starts the installed firmware of a badge in its bootloader. */
async function onLeave() {
  try {
    const port = await pickPort(isBootloaderPort);
    if (!port) return fail("connect", NO_PORT);
    if (isBadgePort(port)) return fail("connect", "This badge is running, it is not in the bootloader.");
    await leaveBootloader(port);
    show("connect");
    say($("status"), "The badge starts now. This takes about 10 seconds.");
  } catch (e) {
    say($("error"), errorText(e));
  } finally {
    $("panel").scrollIntoView({ block: "nearest" });
  }
}

/* Languages */

let catalog = [];

async function loadCatalog() {
  try {
    const resp = await fetch("languages.json");
    if (!resp.ok) throw new Error("language list request failed");
    catalog = (await resp.json()).languages.filter((l) => isValidCode(l.code));
  } catch {
    $("lang-list").replaceChildren();
    say($("lang-error"), "The language list is not available on this server.");
    return;
  }
  $("lang-list").replaceChildren(...catalog.map((lang) => {
    const label = document.createElement("label");
    const box = document.createElement("input");
    box.type = "checkbox";
    box.value = lang.code;
    label.append(box, lang.name);
    return label;
  }));
  $("lang-install").disabled = false;
}

async function onLanguages(event) {
  event.preventDefault();
  const status = $("lang-status");
  const error = $("lang-error");
  say(error, "");
  say(status, "");
  const codes = [...$("lang-list").querySelectorAll("input:checked")].map((b) => b.value);
  const chosen = catalog.filter((l) => codes.includes(l.code));
  const pin = $("lang-pin").value;
  if (chosen.length === 0) return say(error, "Tick at least one language.");
  if (pin && !isValidPin(pin)) {
    say(error, PIN_FORMAT);
    return $("lang-pin").focus();
  }
  const port = await requestBadgePort().catch(() => null);
  if (!port) return say(error, NO_PORT);
  if (isBootloaderPort(port)) {
    return say(error, "This badge is in its bootloader. Start it first, see \"The badge is stuck in the bootloader\".");
  }
  const progress = $("lang-progress");
  $("lang-install").disabled = true;
  progress.value = 0;
  progress.hidden = false;
  try {
    say(status, "Downloading...");
    const files = await Promise.all(chosen.map(async (l) => ({
      code: l.code,
      data: await downloadVerified(l.file, l.size, l.sha256),
      kbd: l.kbd ? await downloadVerified(l.kbd, l.kbd_size, l.kbd_sha256) : null,
    })));
    say(status, "Writing to the badge...");
    const result = await installLanguages(port, pin, files, (f) => { progress.value = f; });
    const names = chosen.map((l) => l.name).join(", ");
    say(status, `${names} added. ${result.deferred ? "Close the message on the badge, then choose" : "Choose"} the language under Settings, Language.`);
  } catch (e) {
    say(status, "");
    say(error, errorText(e));
  } finally {
    $("lang-pin").value = "";
    progress.hidden = true;
    $("lang-install").disabled = false;
  }
}

async function loadRelease() {
  try {
    const { version } = await (await fetch("manifest.json")).json();
    release = version.replace(/^v/, "");
    say($("release"), release);
  } catch { /* The page works without the number. */ }
}

loadRelease();
if ("serial" in navigator) {
  show("connect", false);
  $("connect").addEventListener("click", onConnect);
  $("install").addEventListener("click", onInstall);
  $("again").addEventListener("click", () => show("connect"));
  document.querySelectorAll("[data-leave]").forEach((b) => b.addEventListener("click", onLeave));
  $("lang-form").addEventListener("submit", onLanguages);
  loadCatalog();
} else {
  show(/Android/.test(navigator.userAgent) ? "android" : "unsupported", false);
  $("lang-list").replaceChildren();
  say($("lang-error"), "Adding languages needs Chrome or Edge on a computer.");
}
