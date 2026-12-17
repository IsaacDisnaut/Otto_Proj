#!/usr/bin/env python3
"""
ไคลเอนต์เสียงของออตโต้บอท: พูด -> แปลงเป็นข้อความ (STT) -> ส่งให้เว็บทาง MQTT
-> เว็บให้ AI ตอบ -> รับคำตอบจาก topic speech -> อ่านออกเสียง (TTS)

    [ไมค์] --arecord--> STT (Google, th-TH) --MQTT--> ottobot/chat/in --> เว็บ + AI
    [ลำโพง] <--aplay/miniaudio-- TTS (Azure) <--MQTT-- ottobot/speech <-- เว็บ

ค่าตั้งค่าอยู่ใน CONFIG ในไฟล์นี้ ส่วนค่าลับ (รหัส MQTT, Azure key) อยู่ใน secrets_local.py (ไม่ถูก commit)
เสียงพูด: เรียก Azure Speech ตรงก่อน (AZURE_KEY / AZURE_REGION ใน CONFIG)
ถ้า Azure ใช้ไม่ได้ จะขอจาก /api/tts ของเว็บ และสุดท้ายเรียก Edge ตรงจาก Python

ข้อสำคัญ: เว็บเป็นคนส่งข้อความให้ AI ตอบ ในหน้าเว็บ ต้องเปิดเว็บไว้อย่างน้อย 1 แท็บ
และเปิดสวิตช์ "ตอบหุ่นอัตโนมัติ" ไว้ ไม่งั้นจะไม่มีคำตอบกลับมา

ติดตั้ง (ครั้งแรก) บน Linux ต้องมี arecord / aplay (แพ็กเกจ alsa-utils) ในเครื่อง:
    cd python
    python3 -m venv .venv
    .venv/bin/pip install -r requirements.txt

ติดตั้งบน Windows (ไม่ต้องมี arecord/aplay ใช้ไมค์/ลำโพงผ่าน miniaudio แทน):
    cd python
    py -3.12 -m venv .venv-win
    .venv-win\\Scripts\\pip install -r requirements.txt
    python voice_client.py --list-devices      ดูรายการไมค์/ลำโพง

วิธีใช้ (รันด้วย .venv/bin/python หรือ source .venv/bin/activate ก่อน):
    python voice_client.py            ฟังต่อเนื่อง พูดได้เลยไม่ต้องกดปุ่ม (เงียบ 0.8 วินาที = จบประโยค)
    python voice_client.py --text     พิมพ์ข้อความแทนการพูด (ไว้ทดสอบเมื่อไม่มีไมค์)
    python voice_client.py --device plughw:1,0   เลือกไมค์ (ดูรายการด้วย arecord -l)
    python voice_client.py --threshold 800       ห้องเสียงดัง / ไมค์จับเสียงรบกวนบ่อย ให้เพิ่มค่านี้
    python voice_client.py --web http://192.168.1.10:3000   เว็บอยู่คนละเครื่อง
"""

from __future__ import annotations

import argparse
import asyncio
from array import array
from collections import deque
import json
import math
import os
import queue
import shutil
import ssl
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request
import uuid
from pathlib import Path
from urllib.parse import urlparse

IS_WINDOWS = sys.platform == "win32"

# ถ้าถูกรันด้วย Python ของระบบ (เช่นกดปุ่ม ▶ ใน VS Code) ให้สลับไปใช้ venv ของโปรเจกต์เอง
# Linux ใช้ python/.venv   Windows ใช้ python/.venv-win (แยกกัน เพราะ venv ใช้ข้ามระบบไม่ได้)
if IS_WINDOWS:
    _VENV_PY = Path(__file__).resolve().parent / ".venv-win" / "Scripts" / "python.exe"
else:
    _VENV_PY = Path(__file__).resolve().parent / ".venv" / "bin" / "python"
if _VENV_PY.exists() and Path(sys.prefix).resolve() != _VENV_PY.parent.parent.resolve():
    _argv = [str(_VENV_PY), str(Path(__file__).resolve()), *sys.argv[1:]]
    if IS_WINDOWS:  # os.execv บน Windows ไม่ได้แทนที่โปรเซสจริง ทำให้คอนโซลรวน ใช้ subprocess แทน
        try:
            sys.exit(subprocess.call(_argv))
        except KeyboardInterrupt:
            sys.exit(130)
    os.execv(str(_VENV_PY), _argv)

# คอนโซล Windows อาจไม่ใช่ UTF-8 พิมพ์ภาษาไทยแล้วจะ error / เปิดสี ANSI ให้แถบระดับเสียง
if IS_WINDOWS:
    for _s in (sys.stdout, sys.stderr):
        try:
            _s.reconfigure(encoding="utf-8")
        except Exception:
            pass
    os.system("")

import edge_tts
import miniaudio
import paho.mqtt.client as mqtt
import speech_recognition as sr

CONFIG_DIR = Path(__file__).resolve().parent  # ใช้หา CA_FILE แบบ path สัมพัทธ์ (ถ้ามี)


# --------------------------------------------------------------------------- #
#  ค่าตั้งค่าทั้งหมด (ไม่อ่าน config/*.txt ของเว็บ)
#  ค่าลับ (รหัส MQTT, Azure key) อยู่ใน secrets_local.py ข้างไฟล์นี้ (ไม่ถูก commit)
#  ถ้ายังไม่มี ให้คัดลอก secrets_local.example.py เป็น secrets_local.py แล้วใส่ค่าจริง
# --------------------------------------------------------------------------- #

sys.path.insert(0, str(Path(__file__).resolve().parent))
try:
    import secrets_local as _secrets
except ImportError:
    print("[!] ไม่พบ python/secrets_local.py — คัดลอกจาก secrets_local.example.py แล้วใส่รหัส MQTT / Azure key")
    _secrets = None


def _secret(name: str, default: str = "") -> str:
    return str(getattr(_secrets, name, default) or default)


CONFIG: dict[str, dict[str, str]] = {
    "mqtt": {
        "BROKER_URL": _secret("MQTT_BROKER_URL", "mqtt://localhost:1883"),
        "USERNAME": _secret("MQTT_USERNAME"),
        "PASSWORD": _secret("MQTT_PASSWORD"),
        "TOPIC_CHAT_IN": "ottobot/chat/in",
        "TOPIC_SPEECH": "ottobot/speech",
        "TOPIC_WEATHER_REQUEST": "ottobot/weather/request",
        "TOPIC_MOTION_START": "ottobot/motion/start",
        "QOS": "0",
        "PROTOCOL_VERSION": "4",
        "KEEPALIVE": "60",
        "REJECT_UNAUTHORIZED": "true",
        "CA_FILE": "",
    },
    "tts": {
        # Azure Speech (TTS หลัก) — ไม่มี AZURE_KEY ใน secrets_local.py = ใช้เว็บ / Edge แทน
        "AZURE_KEY": _secret("AZURE_KEY"),
        "AZURE_REGION": _secret("AZURE_REGION", "eastasia"),
        "VOICE": "th-TH-PremwadeeNeural",
        "LANG": "th-TH",
        "SPEED": "1.0",
    },
}


def read_config(name: str) -> dict[str, str]:
    return dict(CONFIG.get(name, {}))


# --------------------------------------------------------------------------- #
#  MQTT
# --------------------------------------------------------------------------- #

class Bridge:
    """เชื่อมต่อ broker ส่งข้อความเข้าแชท และรับคำพูดตอบกลับจาก topic speech"""

    def __init__(self, cfg: dict[str, str]):
        url = urlparse(cfg.get("BROKER_URL") or "mqtt://localhost:1883")
        scheme = url.scheme.lower()
        self.host = url.hostname or "localhost"
        secure = scheme in ("mqtts", "ssl", "tls", "wss")
        websockets = scheme in ("ws", "wss")
        default_port = {"mqtt": 1883, "mqtts": 8883, "ws": 80, "wss": 443}.get(scheme, 1883)
        self.port = url.port or default_port

        self.topic_chat_in = cfg.get("TOPIC_CHAT_IN") or "ottobot/chat/in"
        self.topic_speech = cfg.get("TOPIC_SPEECH") or "ottobot/speech"
        self.qos = int(cfg.get("QOS") or 0)
        self.topic_weather_req = cfg.get("TOPIC_WEATHER_REQUEST") or "ottobot/weather/request"
        self.topic_motion_start = cfg.get("TOPIC_MOTION_START") or "ottobot/motion/start"
        self.replies: "queue.Queue[tuple[str, str]]" = queue.Queue()  # (ข้อความ, id ของท่าทางที่มาคู่กัน)
        self._started: deque[str] = deque(maxlen=50)  # id ของท่าที่มอเตอร์เริ่มขยับแล้ว
        self._started_cv = threading.Condition()
        self.weather_pending = threading.Event()  # มีคนขอพยากรณ์อากาศ รายงานจะตามมาอีกข้อความ
        self.connected = threading.Event()

        # clientId ต้องไม่ซ้ำกับเว็บและหุ่น ไม่งั้น broker จะเตะกันหลุด
        self.client = mqtt.Client(
            mqtt.CallbackAPIVersion.VERSION2,
            client_id=f"ottobot-voice-{uuid.uuid4().hex[:6]}",
            transport="websockets" if websockets else "tcp",
            protocol=mqtt.MQTTv5 if cfg.get("PROTOCOL_VERSION") == "5" else mqtt.MQTTv311,
        )
        if websockets:
            self.client.ws_set_options(path=url.path or "/mqtt")
        if cfg.get("USERNAME"):
            self.client.username_pw_set(cfg["USERNAME"], cfg.get("PASSWORD") or None)
        if secure:
            ca = cfg.get("CA_FILE") or None
            if ca and not os.path.isabs(ca):
                ca = str(CONFIG_DIR.parent / ca)
            verify = (cfg.get("REJECT_UNAUTHORIZED") or "true").lower() not in ("0", "false", "no", "off")
            self.client.tls_set(ca_certs=ca, cert_reqs=ssl.CERT_REQUIRED if verify else ssl.CERT_NONE)
            self.client.tls_insecure_set(not verify)

        self.client.on_connect = self._on_connect
        self.client.on_disconnect = self._on_disconnect
        self.client.on_message = self._on_message
        self.keepalive = int(cfg.get("KEEPALIVE") or 60)

    def start(self) -> None:
        print(f"[MQTT] กำลังเชื่อมต่อ {self.host}:{self.port} ...")
        self.client.connect_async(self.host, self.port, keepalive=self.keepalive)
        self.client.loop_start()
        if not self.connected.wait(15):
            raise SystemExit("[MQTT] เชื่อมต่อไม่ได้ภายใน 15 วินาที — ตรวจ BROKER_URL / USERNAME / PASSWORD ใน config/mqtt.txt")

    def stop(self) -> None:
        self.client.loop_stop()
        self.client.disconnect()

    def _on_connect(self, client, _userdata, _flags, reason_code, _props=None):
        if reason_code.is_failure:
            print(f"[MQTT] เชื่อมต่อถูกปฏิเสธ: {reason_code}")
            return
        client.subscribe(self.topic_speech, qos=self.qos)
        client.subscribe(self.topic_weather_req, qos=self.qos)
        client.subscribe(self.topic_motion_start, qos=self.qos)
        print(f"[MQTT] เชื่อมต่อแล้ว  ส่งไป: {self.topic_chat_in}  รับคำตอบจาก: {self.topic_speech}")
        self.connected.set()

    def _on_disconnect(self, _client, _userdata, _flags, reason_code, _props=None):
        self.connected.clear()
        if reason_code != 0:
            print(f"[MQTT] หลุดการเชื่อมต่อ ({reason_code}) กำลังต่อใหม่...")

    def _on_message(self, _client, _userdata, msg):
        if msg.topic == self.topic_weather_req:
            self.weather_pending.set()
            return
        raw = msg.payload.decode("utf-8", errors="replace").strip()
        text, motion_id = raw, ""
        try:
            data = json.loads(raw)
            if isinstance(data, dict):
                if msg.topic == self.topic_motion_start:
                    with self._started_cv:
                        self._started.append(str(data.get("id") or ""))
                        self._started_cv.notify_all()
                    return
                motion_id = str(data.get("motionId") or "")
                text = str(data.get("text") or data.get("speech") or data.get("message") or "")
        except json.JSONDecodeError:
            pass
        if text.strip():
            self.replies.put((text.strip(), motion_id))

    def wait_motion_start(self, motion_id: str, timeout: float = 4.0) -> None:
        """รอให้หุ่นแจ้งว่ามอเตอร์เริ่มขยับ ถ้าไม่มีท่าทางหรือหุ่นไม่ตอบก็พูดเลย"""
        if not motion_id:
            return
        with self._started_cv:
            if not self._started_cv.wait_for(lambda: motion_id in self._started, timeout):
                print("[หุ่น] ไม่ได้รับสัญญาณเริ่มขยับ — พูดเลย")

    def send_chat(self, text: str) -> None:
        payload = json.dumps({"text": text, "source": "voice-client"}, ensure_ascii=False)
        self.client.publish(self.topic_chat_in, payload, qos=self.qos).wait_for_publish(10)


# --------------------------------------------------------------------------- #
#  STT: ฟังไมค์ต่อเนื่องด้วย arecord ตัดช่วงที่พูด แล้วส่งให้ Google แปลงเป็นข้อความไทย
# --------------------------------------------------------------------------- #

SAMPLE_RATE = 16000
FRAME_MS = 30
FRAME_BYTES = SAMPLE_RATE * 2 * FRAME_MS // 1000  # 16-bit mono


def frame_rms(frame: bytes) -> float:
    samples = array("h", frame)
    if not samples:
        return 0.0
    return math.sqrt(sum(x * x for x in samples) / len(samples))


METER_WIDTH = 30
METER_FLOOR_DB = -60.0


def _db(rms: float) -> float:
    return 20 * math.log10(max(rms, 1.0) / 32768)


def _meter_pos(rms: float) -> int:
    """แปลงความดังเป็นตำแหน่งบนแถบ (สเกล dB ให้เสียงเบา ๆ ก็ยังเห็นขยับ)"""
    ratio = (_db(rms) - METER_FLOOR_DB) / -METER_FLOOR_DB
    return max(0, min(METER_WIDTH, round(ratio * METER_WIDTH)))


USE_ALSA = not IS_WINDOWS and shutil.which("arecord") is not None and shutil.which("aplay") is not None


def list_audio_devices() -> None:
    devs = miniaudio.Devices()
    print("ไมค์ (ใช้กับ --device ด้วยเลขลำดับหรือบางส่วนของชื่อ):")
    for i, d in enumerate(devs.get_captures()):
        print(f"  [{i}] {d['name']}")
    print("ลำโพง:")
    for i, d in enumerate(devs.get_playbacks()):
        print(f"  [{i}] {d['name']}")


def find_capture_id(device: str | None):
    """แปลง --device (เลขลำดับ หรือบางส่วนของชื่อ) เป็น id ของไมค์ใน miniaudio"""
    if not device:
        return None
    caps = miniaudio.Devices().get_captures()
    if device.isdigit() and int(device) < len(caps):
        return caps[int(device)]["id"]
    for d in caps:
        if device.lower() in d["name"].lower():
            return d["id"]
    raise RuntimeError(f"ไม่พบไมค์ '{device}' — ดูรายการด้วย --list-devices")


class MiniaudioMic:
    """อ่านเสียงไมค์ผ่าน miniaudio (ใช้บน Windows หรือเครื่องที่ไม่มี arecord) ให้หน้าตาเหมือน stdout ของ arecord"""

    def __init__(self, device: str | None):
        self._q: queue.Queue[bytes] = queue.Queue()
        self._buf = bytearray()
        self._dev = miniaudio.CaptureDevice(
            input_format=miniaudio.SampleFormat.SIGNED16,
            nchannels=1,
            sample_rate=SAMPLE_RATE,
            buffersize_msec=FRAME_MS,
            device_id=find_capture_id(device),
        )
        gen = self._sink()
        next(gen)
        self._dev.start(gen)

    def _sink(self):
        while True:
            data = yield
            self._q.put(bytes(data))

    def read(self, n: int) -> bytes:
        while len(self._buf) < n:
            try:
                self._buf += self._q.get(timeout=5)
            except queue.Empty:
                raise RuntimeError("ไมค์ไม่ส่งเสียงมาเลย 5 วินาที — ลองเลือกไมค์ด้วย --device (ดู --list-devices)") from None
        out = bytes(self._buf[:n])
        del self._buf[:n]
        return out

    def close(self) -> None:
        self._dev.close()


class Listener:
    """
    ฟังไมค์ต่อเนื่องด้วย arecord (Linux) หรือ miniaudio (Windows) แล้วตัดช่วงที่มีคนพูดออกมาเอง (ไม่ต้องกดปุ่ม)
    - เริ่มอัดเมื่อเสียงดังกว่าเกณฑ์ติดกันสั้น ๆ
    - จบประโยคเมื่อเงียบต่อเนื่องตามเวลาที่ตั้งไว้
    - ระหว่างรอคำตอบและตอนลำโพงพูด จะปิดไมค์ไว้ ไม่ให้หุ่นได้ยินเสียงตัวเอง
    """

    def __init__(self, device: str | None, threshold: float | None, silence_s: float, max_s: float):
        self.device = device
        self.threshold = threshold
        self.silence_frames = max(1, int(silence_s * 1000 / FRAME_MS))
        self.max_frames = int(max_s * 1000 / FRAME_MS)
        self.start_frames = 3                         # ดังติดกัน ~90 มิลลิวินาทีถึงนับว่าเริ่มพูด
        self.preroll_frames = int(300 / FRAME_MS)     # เก็บเสียงก่อนเริ่มพูดไว้ ~0.3 วินาที ไม่ให้คำแรกขาด
        self.min_speech_frames = int(400 / FRAME_MS)  # สั้นกว่า 0.4 วินาทีถือเป็นเสียงรบกวน
        self.proc: subprocess.Popen | None = None
        self.show_meter = sys.stdout.isatty()
        self._peak = 0.0
        self._meter_tick = 0

    def _meter(self, rms: float, recording: bool, force: bool = False) -> None:
        """วาดแถบระดับเสียงบรรทัดเดียว ทับที่เดิม (~10 ครั้ง/วินาที)"""
        if not self.show_meter:
            return
        self._peak = max(rms, self._peak * 0.85)  # ค่าสูงสุดค่อย ๆ ลดลง ให้อ่านง่าย
        self._meter_tick += 1
        if not force and self._meter_tick % 3:
            return
        level = _meter_pos(self._peak)
        mark = _meter_pos(self.threshold or 0)
        color = "\033[91m" if recording else ("\033[93m" if self._peak > (self.threshold or 0) else "\033[92m")
        cells = []
        for i in range(METER_WIDTH):
            if i == mark:
                cells.append("\033[0m|")
            elif i < level:
                cells.append(f"{color}█")
            else:
                cells.append("\033[90m·")
        state = "\033[91m● กำลังอัด\033[0m" if recording else "\033[92m○ รอเสียง \033[0m"
        sys.stdout.write(f"\r  {state} [{''.join(cells)}\033[0m] {_db(self._peak):6.1f} dB\033[K")
        sys.stdout.flush()

    def clear_meter(self) -> None:
        if self.show_meter:
            sys.stdout.write("\r\033[K")
            sys.stdout.flush()

    def _open(self):
        if not USE_ALSA:
            return MiniaudioMic(self.device)
        cmd = ["arecord", "-q", "-f", "S16_LE", "-r", str(SAMPLE_RATE), "-c", "1", "-t", "raw"]
        if self.device:
            cmd += ["-D", self.device]
        return subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def _read(self) -> bytes:
        assert self.proc
        if isinstance(self.proc, MiniaudioMic):
            return self.proc.read(FRAME_BYTES)
        assert self.proc.stdout
        frame = self.proc.stdout.read(FRAME_BYTES)
        if len(frame) < FRAME_BYTES:
            err = self.proc.stderr.read().decode(errors="replace").strip() if self.proc.stderr else ""
            raise RuntimeError(f"ไมค์หยุดส่งเสียง: {err or 'ไม่ทราบสาเหตุ'} — ลองเลือกไมค์ด้วย --device")
        return frame

    def pause(self) -> None:
        self.clear_meter()
        if isinstance(self.proc, MiniaudioMic):
            self.proc.close()
            self.proc = None
        elif self.proc:
            self.proc.terminate()
            self.proc.wait()
            self.proc = None

    def calibrate(self) -> None:
        if self.threshold:
            print(f"[ไมค์] เกณฑ์ความดัง {self.threshold:.0f} (ตั้งเอง)")
            return
        print("[ไมค์] กำลังวัดเสียงรบกวนในห้อง 1 วินาที อย่าเพิ่งพูด...")
        self.proc = self._open()
        levels = sorted(frame_rms(self._read()) for _ in range(1000 // FRAME_MS))
        self.pause()
        noise = levels[len(levels) // 2]
        self.threshold = max(noise * 3, 300.0)
        print(f"[ไมค์] เสียงรบกวน {noise:.0f} → เกณฑ์เริ่มพูด {self.threshold:.0f} (ปรับเองได้ด้วย --threshold)")

    def listen(self) -> bytes:
        """รอจนมีคนพูดจบหนึ่งประโยค แล้วคืนเสียง PCM 16 kHz"""
        assert self.threshold
        self.proc = self._open()
        preroll: deque[bytes] = deque(maxlen=self.preroll_frames)
        loud_run = 0
        while True:
            frame = self._read()
            preroll.append(frame)
            rms = frame_rms(frame)
            self._meter(rms, recording=False)
            loud_run = loud_run + 1 if rms > self.threshold else 0
            if loud_run < self.start_frames:
                continue

            # เริ่มพูดแล้ว เก็บไปจนกว่าจะเงียบนานพอหรือยาวเกินกำหนด
            voiced = list(preroll)
            quiet_run = 0
            speech_frames = loud_run
            while quiet_run < self.silence_frames and len(voiced) < self.max_frames:
                frame = self._read()
                voiced.append(frame)
                rms = frame_rms(frame)
                self._meter(rms, recording=True)
                if rms > self.threshold * 0.6:
                    quiet_run = 0
                    speech_frames += 1
                else:
                    quiet_run += 1

            if speech_frames >= self.min_speech_frames:
                self.pause()
                self.clear_meter()
                return b"".join(voiced)
            preroll.clear()
            loud_run = 0


def transcribe(pcm: bytes, lang: str) -> str:
    try:
        audio = sr.AudioData(pcm, SAMPLE_RATE, 2)
        return sr.Recognizer().recognize_google(audio, language=lang).strip()
    except sr.UnknownValueError:
        return ""
    except sr.RequestError as e:
        print(f"[STT] เรียกบริการแปลงเสียงไม่สำเร็จ: {e}")
        return ""


# --------------------------------------------------------------------------- #
#  TTS: ขอเสียงจากเว็บ (/api/tts) ถ้าไม่ได้ค่อยเรียก Edge ตรง
#       -> ถอดไฟล์เสียงด้วย miniaudio -> เล่นผ่าน aplay
# --------------------------------------------------------------------------- #

def _xml_escape(s: str) -> str:
    return (s.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")
             .replace('"', "&quot;").replace("'", "&apos;"))


def synthesize_via_azure(text: str, cfg: dict[str, str]) -> bytes:
    """เรียก Azure Speech TTS ตรง (REST + SSML แบบเดียวกับฝั่งเว็บ) ได้ไฟล์ mp3 กลับมา"""
    lang = cfg.get("LANG") or "th-TH"
    voice = cfg.get("VOICE") or "th-TH-PremwadeeNeural"
    ssml = (
        f"<speak version='1.0' xml:lang='{lang}'>"
        f"<voice xml:lang='{lang}' name='{voice}'>"
        f"<prosody rate='{speed_to_rate(cfg.get('SPEED'))}'>{_xml_escape(text)}</prosody>"
        "</voice></speak>"
    )
    region = cfg.get("AZURE_REGION") or "eastasia"
    req = urllib.request.Request(
        f"https://{region}.tts.speech.microsoft.com/cognitiveservices/v1",
        data=ssml.encode("utf-8"),
        headers={
            "Ocp-Apim-Subscription-Key": cfg["AZURE_KEY"],
            "Content-Type": "application/ssml+xml",
            "X-Microsoft-OutputFormat": "audio-24khz-48kbitrate-mono-mp3",
            "User-Agent": "ottobot-voice-client",
        },
        method="POST",
    )
    try:
        with urllib.request.urlopen(req, timeout=30) as res:
            return res.read()
    except urllib.error.HTTPError as e:
        detail = e.read().decode("utf-8", errors="replace").strip()[:200]
        raise RuntimeError(f"Azure ตอบกลับ HTTP {e.code} {detail}".strip()) from None


def synthesize_via_web(text: str, web_url: str) -> bytes:
    """ให้เว็บสร้างเสียง (/api/tts) ตามผู้ให้บริการที่ตั้งไว้ใน config/tts.txt"""
    req = urllib.request.Request(
        f"{web_url.rstrip('/')}/api/tts",
        data=json.dumps({"text": text}, ensure_ascii=False).encode("utf-8"),
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    try:
        with urllib.request.urlopen(req, timeout=30) as res:
            if not res.headers.get("Content-Type", "").startswith("audio/"):
                raise RuntimeError("เว็บไม่ได้ส่งไฟล์เสียงกลับมา")
            return res.read()
    except urllib.error.HTTPError as e:
        try:
            detail = json.loads(e.read().decode("utf-8")).get("error", "")
        except Exception:
            detail = ""
        raise RuntimeError(f"HTTP {e.code} {detail}".strip()) from None


async def _synthesize_edge(text: str, voice: str, rate: str) -> bytes:
    chunks: list[bytes] = []
    async for chunk in edge_tts.Communicate(text, voice, rate=rate).stream():
        if chunk["type"] == "audio":
            chunks.append(chunk["data"])
    return b"".join(chunks)


def synthesize_via_edge(text: str, voice: str, rate: str) -> bytes:
    """สำรอง: เรียก Edge ตรงจาก Python (บางครั้งบริการตัดการเชื่อมต่อทิ้ง จึงลองซ้ำ)"""
    for attempt in range(3):
        try:
            return asyncio.run(_synthesize_edge(text, voice, rate))
        except Exception as e:
            if attempt == 2 or "429" in str(e):
                raise
            time.sleep(1)
    return b""


def speak(text: str, voice: str, rate: str, web_url: str | None, before_play=None) -> None:
    """สร้างเสียง: Azure ตรงก่อน -> ถ้าไม่ได้ ขอจากเว็บ -> ถ้ายังไม่ได้ เรียก Edge ตรง"""
    audio = b""
    tts_cfg = read_config("tts")
    if tts_cfg.get("AZURE_KEY"):
        try:
            audio = synthesize_via_azure(text, tts_cfg)
        except Exception as e:
            print(f"[TTS] Azure ไม่สำเร็จ ({e}) — ลองทางสำรอง")
    if not audio and web_url:
        try:
            audio = synthesize_via_web(text, web_url)
        except Exception as e:
            if "429" in str(e):  # โดนจำกัดคำขออยู่ ยิงซ้ำไปที่เดิมจะยิ่งโดนนานขึ้น
                print(f"[TTS] ข้ามเสียงประโยคนี้: {e}")
                return
            print(f"[TTS] สร้างเสียงผ่านเว็บไม่สำเร็จ ({e}) — ลองเรียก Edge ตรง")
    if not audio:
        try:
            audio = synthesize_via_edge(text, voice, rate)
        except Exception as e:
            print(f"[TTS] สร้างเสียงไม่สำเร็จ: {e}")
            return
    if not audio:
        print("[TTS] ได้ไฟล์เสียงเปล่ากลับมา — ตรวจ VOICE ใน config/tts.txt")
        return
    try:
        pcm = miniaudio.decode(audio, output_format=miniaudio.SampleFormat.SIGNED16)
    except miniaudio.DecodeError as e:
        print(f"[TTS] ถอดไฟล์เสียงไม่ได้: {e}")
        return
    if before_play:  # เตรียมเสียงเสร็จแล้ว รอจังหวะก่อนเล่น
        before_play()
    if USE_ALSA:
        subprocess.run(
            ["aplay", "-q", "-f", "S16_LE", "-r", str(pcm.sample_rate), "-c", str(pcm.nchannels)],
            input=pcm.samples.tobytes(),
            check=False,
        )
    else:
        play_pcm(pcm)


def play_pcm(pcm) -> None:
    """เล่นเสียงผ่านลำโพงหลักด้วย miniaudio (Windows / เครื่องที่ไม่มี aplay) แล้วรอจนเล่นจบ"""
    samples = pcm.samples
    nch = pcm.nchannels
    done = threading.Event()

    def stream():
        pos = 0
        required = yield array("h")
        while pos < len(samples):
            n = required * nch
            required = yield samples[pos:pos + n]
            pos += n
        done.set()
        while True:  # ส่งเสียงเงียบต่อจนกว่าจะปิดอุปกรณ์ กันเสียงท้ายขาด/คลิก
            required = yield array("h", bytes(required * nch * 2))

    with miniaudio.PlaybackDevice(
        output_format=miniaudio.SampleFormat.SIGNED16, nchannels=nch, sample_rate=pcm.sample_rate
    ) as dev:
        gen = stream()
        next(gen)
        dev.start(gen)
        duration = len(samples) / nch / pcm.sample_rate
        done.wait(timeout=duration + 5)
        time.sleep(0.25)  # รอ buffer สุดท้ายออกลำโพง


def speed_to_rate(speed: str | None) -> str:
    try:
        pct = round((float(speed or 1.0) - 1.0) * 100)
    except ValueError:
        pct = 0
    return f"{pct:+d}%"


# --------------------------------------------------------------------------- #
#  วนรับคำสั่ง
# --------------------------------------------------------------------------- #

def main() -> None:
    parser = argparse.ArgumentParser(description="ไคลเอนต์เสียง STT/TTS ของออตโต้บอท")
    parser.add_argument("--text", action="store_true", help="พิมพ์ข้อความแทนการพูด")
    parser.add_argument(
        "--device",
        help="ไมค์ที่จะใช้: Linux ใช้ชื่อของ arecord เช่น plughw:1,0 / Windows ใช้เลขลำดับหรือบางส่วนของชื่อ (ดู --list-devices)",
    )
    parser.add_argument("--list-devices", action="store_true", help="แสดงรายการไมค์และลำโพงแล้วออก")
    parser.add_argument("--threshold", type=float, help="เกณฑ์ความดังที่นับว่าเริ่มพูด (ค่าเริ่มต้น: วัดจากเสียงในห้องเอง)")
    parser.add_argument("--silence", type=float, default=0.8, help="เงียบกี่วินาทีถึงนับว่าพูดจบ (ค่าเริ่มต้น 0.8)")
    parser.add_argument("--max", type=float, default=15, help="ความยาวสูงสุดต่อประโยค วินาที (ค่าเริ่มต้น 15)")
    parser.add_argument(
        "--web",
        default=os.environ.get("OTTO_WEB_URL", "http://localhost:3000"),
        help="ที่อยู่เว็บสำหรับขอเสียง TTS (ค่าเริ่มต้น http://localhost:3000, ใส่ none เพื่อเรียก Edge ตรง)",
    )
    parser.add_argument("--timeout", type=float, default=60, help="วินาทีที่รอคำตอบจากเว็บ (ค่าเริ่มต้น 60)")
    args = parser.parse_args()
    if args.list_devices:
        list_audio_devices()
        return

    tts_cfg = read_config("tts")
    voice = tts_cfg.get("VOICE") or "th-TH-PremwadeeNeural"
    lang = tts_cfg.get("LANG") or "th-TH"
    rate = speed_to_rate(tts_cfg.get("SPEED"))

    bridge = Bridge(read_config("mqtt"))
    bridge.start()
    engine = f"Azure ({tts_cfg.get('AZURE_REGION')})" if tts_cfg.get("AZURE_KEY") else "เว็บ / Edge"
    print(f"[TTS] {engine} เสียง {voice}   [STT] ภาษา {lang}")
    print("กด Ctrl+C เพื่อออก\n")

    listener = None
    if not args.text:
        listener = Listener(args.device, args.threshold, args.silence, args.max)
        listener.calibrate()

    try:
        while True:
            if args.text:
                text = input("⌨  พิมพ์ข้อความ: ").strip()
            else:
                print("🎙  กำลังฟัง... พูดได้เลย")
                pcm = listener.listen()
                print("… กำลังแปลงเสียงเป็นข้อความ")
                text = transcribe(pcm, lang)
                if not text:
                    print("[STT] ฟังไม่ออก ลองพูดใหม่อีกครั้ง\n")
                    continue
            if not text:
                continue

            # ทิ้งคำพูดเก่าที่ค้างอยู่ จะได้ไม่เอาคำตอบของรอบก่อนมาอ่าน
            while not bridge.replies.empty():
                bridge.replies.get_nowait()
            bridge.weather_pending.clear()

            print(f"👤 คุณ: {text}")
            bridge.send_chat(text)
            started = time.monotonic()

            try:
                reply, motion_id = bridge.replies.get(timeout=args.timeout)
            except queue.Empty:
                print(
                    f"[!] ไม่มีคำตอบภายใน {args.timeout:.0f} วินาที — ตรวจว่าเปิดหน้าเว็บไว้ "
                    "และเปิดสวิตช์ \"ตอบหุ่นอัตโนมัติ\" แล้ว\n"
                )
                continue

            print(f"🤖 ออตโต้ ({time.monotonic() - started:.1f} วิ): {reply}")
            speak(
                reply, voice, rate, None if args.web.lower() == "none" else args.web,
                before_play=lambda: bridge.wait_motion_start(motion_id),
            )
            if bridge.weather_pending.is_set():
                try:
                    report, _ = bridge.replies.get(timeout=15)
                    print(f"🌤 {report}")
                    speak(report, voice, rate, None if args.web.lower() == "none" else args.web)
                except queue.Empty:
                    print("[!] ไม่ได้รับพยากรณ์อากาศ — ตรวจว่า Node-RED ทำงานอยู่")
            print()
    except (KeyboardInterrupt, EOFError):
        print("\nออกจากโปรแกรม")
    except RuntimeError as e:
        print(f"[ไมค์] {e}")
    finally:
        if listener:
            listener.pause()
        bridge.stop()


if __name__ == "__main__":
    sys.exit(main())
