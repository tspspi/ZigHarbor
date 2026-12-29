"use strict";

const byId = id => document.getElementById(id);
const dialog = byId("detail");
const form = byId("edit");
let nodes = [];
let focused = null;
let polling = false;
let traceEnabled = false;
let latestStatus;
let restoreBundle;
let restoreSubmitted = false;

async function request(path, method = "GET", data) {
  const options = { method };
  if (data !== undefined) {
    options.headers = { "Content-Type": "application/json" };
    options.body = JSON.stringify(data);
  }
  const response = await fetch(path, options);
  const result = await response.json();
  if (!response.ok) throw new Error(result.error || "Request failed");
  return result;
}

function feedback(id, error) {
  const field = byId(id);
  field.hidden = !error;
  field.textContent = error ? error.message : "";
}

function text(tag, value, className) {
  const item = document.createElement(tag);
  item.textContent = value;
  if (className) item.className = className;
  return item;
}

function reading(state) {
  if ("open" in state) return state.open ? "Open" : "Closed";
  if ("motion" in state) return state.motion ? "Motion detected" : "No motion";
  return "No reading yet";
}

function batteryReading(state) {
  const measurements = [];
  if ("battery_percent" in state) measurements.push(`${state.battery_percent}%`);
  if ("battery_voltage_v" in state) measurements.push(`${state.battery_voltage_v.toFixed(1)} V`);
  return measurements.length ? `Battery ${measurements.join(" · ")}` : "";
}

function age(timestamp) {
  if (!timestamp) return "";
  const seconds = Math.max(0, Math.floor((Date.now() - timestamp) / 1000));
  const relative = seconds < 60 ? `${seconds}s ago` : `${Math.floor(seconds / 60)}m ago`;
  return `${relative} · ${new Date(timestamp).toLocaleString()}`;
}

function profileName(node) {
  if (node.state.profile !== "unknown") return node.state.profile;
  return node.interview === "ready" ? "Unidentified device" : "Interview in progress";
}

async function changeAdmission(node, action, errorId) {
  const name = node.label || node.ieee;
  const confirmation = ["reject", "remove"].includes(action) ? action.toUpperCase() : undefined;
  if (confirmation && !window.confirm(`${confirmation} ${name} and ask it to leave the network?`))
    return;
  try {
    await request(`/api/v1/nodes/${node.ieee}/admission`, "POST",
      confirmation ? { action, confirm: confirmation } : { action });
    if (dialog.open) dialog.close();
    await refresh();
  } catch (error) {
    feedback(errorId, error);
  }
}

function showNodes() {
  const filter = byId("filter").value.trim().toLowerCase();
  const accepted = nodes.filter(node => !node.admission || node.admission === "accepted");
  const matches = accepted.filter(node =>
    [node.label, node.location, node.ieee].some(value => value.toLowerCase().includes(filter))
  );
  byId("empty").hidden = matches.length > 0;
  byId("empty").textContent = accepted.length ? "No matching devices." :
    "No accepted devices yet.";
  byId("devices").replaceChildren(...matches.map(node => {
    const card = text("article", "", "device");
    const header = document.createElement("div");
    const freshness = node.state.freshness;
    header.append(text("h3", node.label || node.ieee),
      text("span", freshness, freshness === "current" ? "pill" : "pill stale"));
    const profile = profileName(node);
    const metadata = [profile, node.location, node.state.simulated ? "simulated" : ""].filter(Boolean);
    card.append(header, text("p", metadata.join(" · "), "subtle"), text("strong", reading(node.state)));
    if (node.state.observed_ms) card.append(text("span", age(node.state.observed_ms), "subtle"));
    const battery = batteryReading(node.state);
    if (battery) card.append(text("p", battery, "subtle battery"));
    if (node.state.low_battery || node.state.tamper) {
      card.append(text("p", [node.state.low_battery ? "Low battery" : "",
        node.state.tamper ? "Tamper" : ""].filter(Boolean).join(" · "), "error"));
    }
    const detail = text("button", "Details", "secondary");
    detail.type = "button";
    detail.addEventListener("click", () => openDevice(node));
    card.append(detail);
    return card;
  }));
  const pending = nodes.filter(node => node.admission === "pending");
  byId("pending-panel").hidden = !pending.length;
  byId("pending-devices").replaceChildren(...pending.map(node => {
    const card = text("article", "", "device");
    const actions = text("div", "", "actions");
    for (const [label, action] of [["Accept", "accept"], ["Reject", "reject"]]) {
      const button = text("button", label, action === "reject" ? "secondary" : "");
      button.type = "button";
      button.dataset.admission = action;
      button.addEventListener("click", () => changeAdmission(node, action, "message"));
      actions.append(button);
    }
    card.append(text("h3", node.ieee), text("p", profileName(node), "subtle"), actions);
    return card;
  }));
  const blocked = nodes.filter(node => ["rejected", "removed", "pair_again"].includes(node.admission));
  byId("blocked-panel").hidden = !blocked.length;
  byId("blocked-devices").replaceChildren(...blocked.map(node => {
    const card = text("article", "", "device");
    const waiting = node.admission === "pair_again";
    const status = waiting ? "Ready to pair again" : node.admission === "rejected" ? "Rejected" : "Removed";
    card.append(text("h3", node.label || node.ieee), text("p", status, "subtle"),
      text("p", waiting ? "Open commissioning and put the device in pairing mode." :
        node.leave === "confirmed" ? "Leave confirmed" : "Leave pending"));
    if (!waiting && latestStatus?.device_pair_again) {
      const button = text("button", "Allow pairing again", "secondary");
      button.type = "button";
      button.dataset.admission = "pair_again";
      button.addEventListener("click", () => changeAdmission(node, "pair_again", "message"));
      card.append(button);
    }
    return card;
  }));
}

async function refreshTrace() {
  if (!focused || !dialog.open) return;
  const ieee = focused;
  const trace = await request(`/api/v1/nodes/${ieee}/trace`);
  if (focused !== ieee || !dialog.open) return;
  traceEnabled = trace.enabled;
  byId("trace-toggle").textContent = trace.enabled ? "Disable tracing" : "Enable tracing";
  const prefix = trace.dropped ? `${trace.dropped} older messages overwritten\n` : "";
  byId("trace-output").textContent = prefix + (trace.entries.length ? trace.entries.map(entry =>
    `${new Date(entry.at_ms).toLocaleTimeString()}  ${entry.direction}  endpoint ${entry.endpoint}  cluster 0x${entry.cluster.toString(16)}\n${entry.payload_hex}`
  ).join("\n") : "No captured messages.");
}

async function openDevice(node) {
  focused = node.ieee;
  byId("device-id").textContent = node.ieee;
  byId("detail-title").textContent = node.label || "Device details";
  byId("device-remove").hidden = !latestStatus?.device_admission || node.admission !== "accepted";
  for (const key of ["label", "location", "device_topic", "retain_state"]) {
    form.elements.namedItem(key).value = node[key];
  }
  byId("trace-output").textContent = "";
  feedback("detail-error", null);
  dialog.showModal();
  try { await refreshTrace(); } catch (error) { feedback("detail-error", error); }
}

const networkForm = byId("network-action");
const restoreForm = byId("restore");

function maintenanceMessage(id, message, error = false) {
  const item = byId(id);
  item.hidden = !message;
  item.className = error ? "error" : "maintenance-message";
  item.textContent = message;
}

function networkFields() {
  const action = networkForm.elements.mode.value;
  const target = action !== "resume";
  const forming = action === "form";
  byId("network-target").hidden = !target;
  byId("network-formation").hidden = !forming;
  for (const key of ["coordinator", "extended_pan"]) {
    networkForm.elements.namedItem(key).required = target;
  }
  for (const key of ["pan_id", "channel"]) {
    networkForm.elements.namedItem(key).required = forming;
  }
  const ieee = networkForm.elements.coordinator.value;
  const phrase = target ? `${action.toUpperCase()} ${ieee}` : "RESUME";
  const explanation = forming ? "Use a blank coordinator and an empty device store." :
    target ? "Use the identity of the network already on the connected coordinator." :
    "Reload the coordinator connection and verify the saved network identity.";
  byId("network-action-help").textContent = target && !ieee ? explanation :
    `${explanation} Type ${phrase} to continue.`;
  const available = latestStatus && !latestStatus.restore_pending &&
    ["ready", "network_mismatch", "disconnected"].includes(latestStatus.radio);
  byId("network-submit").disabled = !available ||
    (target && (latestStatus.simulated || !ieee || ieee !== latestStatus.coordinator)) ||
    networkForm.elements.confirm.value !== phrase;
}

function maintenanceStatus(status) {
  latestStatus = status;
  const firmware = [status.firmware, status.firmware_build || ""].filter(Boolean).join(" · build ");
  byId("radio-identity").textContent = status.simulated ? "Simulator connected" :
    [status.coordinator, status.extended_pan, firmware].filter(Boolean).join(" · ") || "Coordinator identity unavailable";
  for (const option of networkForm.elements.mode.options) {
    option.disabled = option.value !== "resume" && status.simulated;
  }
  networkFields();
  restoreFields();
  if (status.restore_pending) {
    maintenanceMessage("restore-feedback", status.restore_error || "Applying configuration restore",
      Boolean(status.restore_error));
  } else if (restoreSubmitted) {
    maintenanceMessage("restore-feedback", "Configuration restored");
    restoreSubmitted = false;
  }
}

function restoreFields() {
  byId("restore-submit").disabled = !latestStatus || latestStatus.restore_pending ||
    !restoreBundle || restoreForm.elements.confirm.value !== "RESTORE";
}

networkForm.elements.mode.addEventListener("change", () => {
  networkForm.elements.confirm.value = "";
  if (latestStatus) {
    networkForm.elements.coordinator.value = latestStatus.coordinator;
    networkForm.elements.extended_pan.value = networkForm.elements.mode.value === "adopt" ?
      latestStatus.extended_pan : "";
  }
  networkFields();
});
networkForm.addEventListener("input", networkFields);
networkForm.addEventListener("submit", async event => {
  event.preventDefault();
  const values = Object.fromEntries(new FormData(networkForm));
  const body = { mode: values.mode, confirm: values.confirm };
  if (values.mode !== "resume") {
    body.coordinator = values.coordinator;
    body.extended_pan = values.extended_pan;
    if (values.mode === "form") {
      body.pan_id = Number(values.pan_id);
      body.channel = Number(values.channel);
    }
  }
  try {
    await request("/api/v1/coordinator", "POST", body);
    networkForm.elements.confirm.value = "";
    networkFields();
    maintenanceMessage("network-action-feedback", "Coordinator action accepted. Watch the network status.");
    await refresh();
  } catch (error) {
    maintenanceMessage("network-action-feedback", error.message, true);
  }
});

restoreForm.elements.bundle.addEventListener("change", async () => {
  restoreBundle = undefined;
  restoreForm.elements.confirm.value = "";
  byId("restore-preview").hidden = true;
  restoreFields();
  const file = restoreForm.elements.bundle.files[0];
  if (!file) return;
  try {
    if (file.size > 500 * 1024) throw new Error("Bundle is too large");
    const bundle = JSON.parse(await file.text());
    if (restoreForm.elements.bundle.files[0] !== file) return;
    if (bundle.version !== 1 || !Array.isArray(bundle.nodes) || !bundle.mqtt) {
      throw new Error("Choose a ZigHarbor configuration bundle");
    }
    restoreBundle = bundle;
    byId("restore-preview").textContent = `${bundle.nodes.length} device records · ${bundle.network?.extended_pan || "No network identity"}`;
    byId("restore-preview").hidden = false;
    maintenanceMessage("restore-feedback", "");
  } catch (error) {
    maintenanceMessage("restore-feedback", error.message, true);
  }
  restoreFields();
});
restoreForm.addEventListener("input", restoreFields);
restoreForm.addEventListener("submit", async event => {
  event.preventDefault();
  if (!restoreBundle) return;
  try {
    await request("/api/v1/restore", "POST", { confirm: restoreForm.elements.confirm.value, bundle: restoreBundle });
    restoreSubmitted = true;
    restoreBundle = undefined;
    restoreForm.reset();
    restoreFields();
    byId("restore-preview").hidden = true;
    maintenanceMessage("restore-feedback", "Configuration restore queued");
    await refresh();
  } catch (error) {
    maintenanceMessage("restore-feedback", error.message, true);
  }
});

async function refresh() {
  if (polling) return;
  polling = true;
  try {
    const [status, inventory] = await Promise.all([
      request("/api/v1/status"), request("/api/v1/nodes")
    ]);
    nodes = inventory;
    maintenanceStatus(status);
    byId("simulation").hidden = !status.simulated;
    byId("radio").textContent = status.radio.replaceAll("_", " ");
    byId("broker").textContent = status.mqtt;
    byId("channel").textContent = status.channel || "—";
    byId("total").textContent = String(nodes.filter(node => !node.admission || node.admission === "accepted").length);
    const issues = [status.radio_error, status.mqtt_error, status.reload_error,
      status.storage_error ? "State storage unavailable" : "",
      status.invalid_node_files ? `${status.invalid_node_files} invalid node files` : ""].filter(Boolean);
    byId("health").textContent = issues.join(" · ");
    byId("health").hidden = !issues.length;
    const joining = status.joining;
    byId("join-state").textContent = joining.state === "open" ?
      `Open · ${Math.ceil(joining.remaining_ms / 1000)} seconds remaining` :
      joining.state === "closed" ? "Joining closed" : `Joining ${joining.state}`;
    const deadline = byId("join-deadline");
    const deadlineTime = deadline.querySelector("time");
    deadline.hidden = joining.state !== "open" || !Number.isFinite(joining.closes_at_ms);
    if (deadline.hidden) {
      deadlineTime.removeAttribute("datetime");
    } else {
      const closingTime = new Date(joining.closes_at_ms);
      deadlineTime.dateTime = closingTime.toISOString();
      deadlineTime.textContent = closingTime.toLocaleTimeString();
    }
    byId("join-open").disabled = status.restore_pending || status.radio !== "ready" ||
      ["opening", "closing"].includes(joining.state);
    byId("join-close").disabled = status.restore_pending || status.radio !== "ready" ||
      !["open", "opening", "failed"].includes(joining.state);
    feedback("message", null);
    showNodes();
    if (dialog.open) await refreshTrace();
  } catch (error) {
    feedback(dialog.open ? "detail-error" : "message", error);
  } finally {
    polling = false;
  }
}

async function join(method) {
  try {
    await request("/api/v1/join-window", method, method === "POST" ? {} : undefined);
    await refresh();
  } catch (error) { feedback("message", error); }
}

byId("join-open").addEventListener("click", () => join("POST"));
byId("join-close").addEventListener("click", () => join("DELETE"));
byId("filter").addEventListener("input", showNodes);
byId("detail-close").addEventListener("click", () => dialog.close());
byId("device-remove").addEventListener("click", () => {
  const node = nodes.find(node => node.ieee === focused);
  if (node) changeAdmission(node, "remove", "detail-error");
});
dialog.addEventListener("close", () => { focused = null; });
byId("trace-toggle").addEventListener("click", async () => {
  try {
    await request(`/api/v1/nodes/${focused}/trace`, traceEnabled ? "DELETE" : "PUT",
      traceEnabled ? undefined : {});
    await refreshTrace();
  } catch (error) { feedback("detail-error", error); }
});
form.addEventListener("submit", async event => {
  event.preventDefault();
  const settings = Object.fromEntries(new FormData(form));
  settings.retain_state = Number(settings.retain_state);
  try {
    await request(`/api/v1/nodes/${focused}`, "PATCH", settings);
    dialog.close();
    await refresh();
  } catch (error) { feedback("detail-error", error); }
});
refresh();
setInterval(refresh, 1500);
