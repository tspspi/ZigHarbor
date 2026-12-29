"""Exercise the actual dashboard using an existing local ChromeDriver."""
import contextlib
import json
import os
from pathlib import Path
import shutil
import signal
import socket
import subprocess
import tempfile
import time
import urllib.request


LOOPBACK = urllib.request.build_opener(urllib.request.ProxyHandler({}))


def request(url, data=None, method=None):
    if data is not None:
        data = json.dumps(data).encode()
    message = urllib.request.Request(
        url, data, {"Content-Type": "application/json"}, method=method
    )
    with LOOPBACK.open(message, timeout=20) as response:
        return json.load(response)


def wait_until(description, check):
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        try:
            if check():
                return
        except ConnectionError:
            pass
        except urllib.error.URLError as error:
            if not isinstance(error.reason, ConnectionError):
                raise
        time.sleep(0.1)
    raise RuntimeError(f"Timed out waiting for {description}")


def local_ports():
    with socket.socket() as first, socket.socket() as second:
        for sock in (first, second):
            sock.bind(("127.0.0.1", 0))
        return first.getsockname()[1], second.getsockname()[1]


@contextlib.contextmanager
def process(name, args, folder):
    filename = folder / f"{name}.log"
    with filename.open("w") as log:
        proc = subprocess.Popen(args, stdout=log, stderr=log, start_new_session=True)
        try:
            try:
                yield
            finally:
                with contextlib.suppress(ProcessLookupError):
                    os.killpg(proc.pid, signal.SIGTERM)
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    with contextlib.suppress(ProcessLookupError):
                        os.killpg(proc.pid, signal.SIGKILL)
                    proc.wait()
        except Exception:
            print(f"{filename.name}:\n{filename.read_text(errors='replace')}")
            raise


def exercise_dashboard(site, driver, folder, chrome, binaries, http_port):
    def wd(path, data=None, method=None):
        return request(driver + path, data, method)["value"]

    wait_until("local ChromeDriver", lambda: wd("/status")["ready"])
    args = [
        "--headless", "--disable-gpu", "--no-first-run", "--no-proxy-server",
        "--disable-background-networking", "--window-size=1280,920",
        f"--user-data-dir={folder / 'profile'}",
    ]
    session_id = wd("/session", {"capabilities": {"alwaysMatch": {
        "browserName": "chrome",
        "goog:chromeOptions": {"binary": chrome, "args": args},
    }}})["sessionId"]
    session = f"/session/{session_id}"

    def js(script):
        return wd(session + "/execute/sync", {"script": script, "args": []})

    def assert_join(state, deadline=None):
        cli = json.loads(subprocess.check_output(
            [binaries / "zigharborctl", "-p", str(http_port), "join-status"],
            timeout=5,
        ))
        rest = request(site + "/api/v1/join-window")
        mcp_response = request(site + "/mcp?api_key=browser-fixture", {
            "jsonrpc": "2.0", "id": 1, "method": "tools/call",
            "params": {"name": "status"},
        })
        mcp = mcp_response["result"]["structuredContent"]["joining"]
        for name, response in (("REST", rest), ("CLI", cli), ("MCP", mcp)):
            if response["state"] != state or response.get("closes_at_ms") != deadline:
                raise RuntimeError(f"{name} returned a different join state: {response}")

    try:
        wd(session + "/url", {"url": site + "/"})
        wait_until("the commissioning button", lambda: js(
            'return document.querySelector("#join-open").disabled === false'))
        js('document.querySelector("#join-open").click()')
        wait_until("both pending devices", lambda: js(
            'return document.querySelectorAll("#pending-devices .device").length === 2'))
        js('setTimeout(() => document.querySelector("#pending-devices [data-admission=reject]").click(), 0)')
        wait_until("reject confirmation", lambda: "REJECT" in wd(session + "/alert/text"))
        wd(session + "/alert/dismiss", {})
        assert js('return document.querySelectorAll("#pending-devices .device").length') == 2
        js('document.querySelector("#pending-devices [data-admission=accept]").click()')
        wait_until("one accepted device", lambda: js(
            'return document.querySelectorAll("#devices .device").length === 1'))
        js('document.querySelector("#pending-devices [data-admission=accept]").click()')
        wait_until("the dashboard deadline and both sensor readings", lambda: js("""
            const cards = document.querySelectorAll(".device strong");
            return !document.querySelector("#join-deadline").hidden &&
                cards.length === 2 &&
                ["Open", "Closed"].includes(cards[0].textContent) &&
                ["Motion detected", "No motion"].includes(cards[1].textContent);
        """))
        deadline = js('return Date.parse(document.querySelector("#join-deadline time").dateTime)')
        assert_join("open", deadline)
        wait_until("reported battery percentage and voltage", lambda: js(
            'return document.querySelector("#devices .battery")?.textContent.includes("34.5% · 3.0 V")'))

        js('document.querySelector(".device button").click()')
        js('document.querySelector("[name=location]").value = "North entry";'
           'document.querySelector("#edit").requestSubmit()')
        wait_until("the saved location", lambda: js("""
            return !document.querySelector("dialog").open &&
                document.querySelector("#devices").textContent.includes("North entry");
        """))
        js('document.querySelector(".device button").click()')
        js('document.querySelector("#trace-toggle").click()')
        wait_until("the live message trace", lambda: js(
            'return document.querySelector("#trace-output").textContent.includes("cluster")'))
        js('document.querySelector("#detail-close").click();'
           'document.querySelector("#join-close").click()')
        wait_until("the closed dashboard state", lambda: js("""
            return document.querySelector("#join-state").textContent === "Joining closed" &&
                document.querySelector("#join-deadline").hidden;
        """))
        assert_join("closed")

        js('document.querySelector(".maintenance").open = true')
        js('document.querySelector("#network-action [name=confirm]").value = "RESUME";'
           'document.querySelector("#network-action [name=confirm]")'
           '.dispatchEvent(new Event("input", {bubbles: true}));'
           'document.querySelector("#network-submit").click()')
        wait_until("coordinator resume", lambda: js(
            'return document.querySelector("#network-action-feedback").textContent.includes("accepted")'
        ))
        wait_until("coordinator ready", lambda: request(site + "/api/v1/status")["radio"] == "ready")

        bundle = request(site + "/api/v1/backup")
        backup_file = folder / "backup.json"
        backup_file.write_text(json.dumps(bundle))
        request(site + "/api/v1/nodes/00124b0000000001", {"location": "Before restore"}, method="PATCH")
        file_input = wd(session + "/element", {
            "using": "css selector", "value": '#restore [name="bundle"]',
        })["element-6066-11e4-a52e-4f735466cecf"]
        wd(session + f"/element/{file_input}/value", {"text": str(backup_file)})
        wait_until("bundle preview", lambda: js(
            'return document.querySelector("#restore-preview").textContent.includes("2 device records")'
        ))
        js('const input = document.querySelector("#restore [name=confirm]");'
           'input.value = "RESTORE"; input.dispatchEvent(new Event("input", {bubbles: true}));'
           'document.querySelector("#restore-submit").click()')
        wait_until("restored location and dashboard result", lambda: js("""
            return document.querySelector("#restore-feedback").textContent === "Configuration restored" &&
                document.querySelector("#devices").textContent.includes("North entry");
        """))
        js('document.querySelector("#devices .device button").click()')
        js('setTimeout(() => document.querySelector("#device-remove").click(), 0)')
        wait_until("remove confirmation", lambda: "REMOVE" in wd(session + "/alert/text"))
        wd(session + "/alert/accept", {})
        wait_until("removed device shown in history", lambda: js("""
            return !document.querySelector("#blocked-panel").hidden &&
                document.querySelector("#blocked-devices").textContent.includes("Removed") &&
                document.querySelectorAll("#devices .device").length === 1;
        """))
        js('document.querySelector("#blocked-panel").open = true;'
           'document.querySelector("#blocked-devices [data-admission=pair_again]").click()')
        wait_until("device allowed to pair again", lambda: js(
            'return document.querySelector("#blocked-devices").textContent.includes("Ready to pair again")'))
        js('document.querySelector("#join-open").click()')
        wait_until("returning device pending again", lambda: js(
            'return document.querySelector("#pending-devices").textContent.includes("00124b0000000001")'))
    finally:
        with contextlib.suppress(OSError):
            wd(session, method="DELETE")


def main():
    chrome = os.environ.get("ZH_CHROME") or shutil.which("chrome") or shutil.which("chromium")
    driver = shutil.which(os.environ.get("ZH_CHROMEDRIVER", "chromedriver"))
    if not chrome or not driver:
        raise SystemExit("test-browser requires an existing Chrome or Chromium and ChromeDriver")
    root = Path(__file__).resolve().parents[1]
    binaries = Path(os.environ.get("ZH_BIN_DIR", root / "build")).resolve()
    http_port, driver_port = local_ports()
    site, webdriver = (f"http://127.0.0.1:{port}" for port in (http_port, driver_port))

    with tempfile.TemporaryDirectory(prefix="zigharbor-browser-") as directory:
        folder = Path(directory)
        key = folder / "test.key"
        key.touch(mode=0o600)
        key.write_text("browser-fixture\n")
        config = folder / "config.json"
        config.write_text(json.dumps({
            "version": 1,
            "state_dir": str(folder / "state"),
            "web_dir": str(root / "web"),
            "serial": {"mode": "simulated", "simulation_period_ms": 250},
            "http": {
                "address": "127.0.0.1",
                "port": http_port,
                "mcp": {"enabled": True, "keys": [{
                    "name": "browser-test", "file": str(key),
                    "permissions": ["device.read"],
                }]},
            },
        }))
        with process("daemon", [binaries / "zigharbord", "-c", config], folder), process(
            "chromedriver", [driver, f"--port={driver_port}", "--allowed-ips=127.0.0.1"], folder
        ):
            exercise_dashboard(site, webdriver, folder, chrome, binaries, http_port)
    print("Dashboard and REST, CLI, and MCP commissioning checks passed")


if __name__ == "__main__":
    main()
