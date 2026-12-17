#!/usr/bin/env python3
import json, socket, subprocess, time, urllib.request, os, signal, sys

proc = subprocess.Popen(["build/client-host"], stdout=subprocess.PIPE,
                        stderr=subprocess.STDOUT, text=True)
def req(path, method="GET"):
    r = urllib.request.Request("http://127.0.0.1:8099" + path, method=method)
    with urllib.request.urlopen(r, timeout=5) as resp:
        return resp.status, resp.read().decode()
try:
    for _ in range(50):
        try:
            code, body = req("/api/status"); break
        except Exception:
            time.sleep(0.1)
    else:
        raise SystemExit("host client did not start")
    st = json.loads(body)
    assert st["version"].endswith("voice"), st
    assert st["voice_available"] is True and st["golive_available"] is False
    assert st["voice"]["phase"] == "idle" and st["voice"]["mic_type"] == 1
    assert "token" not in body.lower()
    code, html = req("/")
    assert "Discord PS4" in html and "Soundboard" not in html
    code, _ = req("/api/login/start", "POST")
    st = json.loads(req("/api/status")[1])
    assert st["login_state"] == "qr_ready", st
    code, svg = req("/api/login/qr.svg")
    assert "<svg" in svg
    ch = json.loads(req("/api/channels")[1])
    assert ch["guilds"][0]["channels"][0]["name"] == "voice"
    code, _ = req("/api/voice/join?guild=1&channel=2", "POST")
    assert code == 200
    st = json.loads(req("/api/status")[1])
    assert st["voice"]["phase"] == "op4_sent", st["voice"]
    assert st["voice"]["guild_id"] == "1" and st["voice"]["channel_id"] == "2"
    req("/api/voice/mute?mute=1&deaf=0", "POST")
    st = json.loads(req("/api/status")[1])
    assert st["voice"]["mute"] is True and st["voice"]["deaf"] is False
    req("/api/voice/mic-type?type=0", "POST")
    st = json.loads(req("/api/status")[1])
    assert st["voice"]["mic_type"] == 0
    req("/api/voice/leave", "POST")
    st = json.loads(req("/api/status")[1])
    assert st["voice"]["phase"] == "idle" and st["voice"]["want_join"] is False
    # plugin UDP diagnostics on :8096 (seq dedup on resend)
    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    udp.connect(("127.0.0.1", 8096))
    udp.send(b"[1] [plugin] v9 audio thread start\n")
    udp.send(b"[2] [plugin] gate OK\n")
    udp.send(b"[1] [plugin] v9 audio thread start\n")
    time.sleep(0.5)
    st = json.loads(req("/api/status")[1])
    assert st["version"] == "0.4.2-voice", st["version"]
    assert st["plugin_diag"]["count"] == 2, st["plugin_diag"]
    assert st["plugin_diag"]["last_seq"] == 2
    assert any("gate OK" in l for l in st["plugin_diag"]["lines"])
    code, log = req("/api/log")
    assert "[plugin-diag] [plugin] gate OK" in log, log[-2000:]
    assert "login/gateway/voice" in log
    req("/api/stop", "POST")
    rc = proc.wait(timeout=5)
    assert rc == 0, rc
    print("host test OK")
finally:
    if proc.poll() is None:
        proc.kill()
