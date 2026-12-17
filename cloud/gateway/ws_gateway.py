# -*- coding: utf-8 -*-
"""S9 桌宠伴侣 · 云端 WebSocket 网关（P0~P3 落地版）

职责：
  - 设备端唯一长连接入口（wss://<host>:8081/ws/{session_id}）
  - 上行：text / pcm(base64) / event / image_req
  - 下行：text / audio(MP3或WAV URL) / image / emotion / system / error
  - 与 AstrBot Open API (/api/v1/chat) 对接（SSE 流式）
  - 复用 AstrBot 已配好的 TTS（百炼 SpeechSynthesizer）与 STT（OpenAI 兼容转写）
  - POST /push 供插件主动推送（桌宠灵魂）

运行：uvicorn ws_gateway:app --host 0.0.0.0 --port 8081
依赖：fastapi uvicorn aiohttp python-multipart websockets
"""

import asyncio
import base64
import hashlib
import io
import itertools
import json
import logging
import os
import re
import shutil
import struct
import subprocess
import time
import uuid
import wave
from pathlib import Path

import aiohttp
from fastapi import FastAPI, HTTPException, Request, WebSocket, WebSocketDisconnect
from fastapi.responses import FileResponse, JSONResponse, StreamingResponse
from fastapi.staticfiles import StaticFiles

# ---------------------------------------------------------------- 配置
BASE_DIR = Path(__file__).resolve().parent
CONFIG_PATH = BASE_DIR / "config.json"
ASTRBOT_CFG_PATH = "/opt/astrbot/data/cmd_config.json"   # 复用 AstrBot 已配好的 provider

DEFAULT_CONFIG = {
    "port": 8081,
    "astrbot_base": "http://127.0.0.1:6185",
    "astrbot_api_key": "",
    "session_prefix": "xz-s31-",
    "tts_enabled": True,
    # 流式 TTS（DashScope SSE → lame → MP3 分块下发）。关掉即回到"整段合成后
    # 落静态文件"的老路径，用于设备端不支持 chunked 时的快速回退。
    "tts_stream": True,
    # 按句流水：LLM 一吐出句子就先合成下发（首响提前，但语音可能先于文字）。
    # 关掉即回到"整段回复一次性 TTS"的老时序。
    "tts_pipeline": True,
    "asr_enabled": True,
    "static_dir": str(BASE_DIR / "static"),
    # AstrBot 的图片/语音落盘目录（宿主机路径；容器内是 /AstrBot/data/attachments）。
    # SSE 只给文件名，设备只会按 URL 取 ⇒ 由网关 /media 代理出去。
    "astrbot_attachments": "/opt/astrbot/data/attachments",
    "command_table": ["打卡", "拍照", "点歌", "换壁纸", "自拍"],
    "log_file": str(BASE_DIR / "gateway.log"),
    "max_pcm_seconds": 10,
    # 小应用（/miniapp/*）下发时要给设备的绝对前缀。设备在 NAT 后，
    # 只能按 URL 去拉源码 ⇒ 必须是公网可达地址，不能靠请求头推断。
    "public_base": "",
}

def load_config() -> dict:
    cfg = dict(DEFAULT_CONFIG)
    if CONFIG_PATH.exists():
        try:
            data = json.loads(CONFIG_PATH.read_text(encoding="utf-8-sig"))
            cfg.update(data)
        except Exception as exc:  # noqa: BLE001
            print(f"[GW] config.json 解析失败，用默认配置: {exc}")
    Path(cfg["static_dir"]).mkdir(parents=True, exist_ok=True)
    return cfg

CONFIG = load_config()

logging.basicConfig(
    level=logging.INFO,
    format="%(asctime)s [GW] %(levelname)s %(message)s",
    handlers=[
        logging.StreamHandler(),
        logging.FileHandler(CONFIG["log_file"], encoding="utf-8"),
    ],
)
log = logging.getLogger("gateway")

app = FastAPI(title="S9 Pet Gateway")
app.mount("/static", StaticFiles(directory=CONFIG["static_dir"]), name="static")

# 设备上传的原始图片（POST /upload/{sid}）。**不能**放进 static_dir：
# 那是给"设备要按 URL 去下载"的文件用的，而上行图片只给云端看，不对外暴露。
UPLOAD_DIR = BASE_DIR / "uploads"
UPLOAD_DIR.mkdir(parents=True, exist_ok=True)
MAX_UPLOAD_BYTES = 4 * 1024 * 1024      # 设备实测 40~90KB，4MB 是硬闸

# 云端媒体（表情包图片 / 语音）对外下载口。
# ★ 为什么需要它：AstrBot 的 SSE 只发**文件名**（`[IMAGE]2026...png`、
#   `[RECORD]...wav`），文件落在宿主机的 attachments 目录里；而设备端只会
#   "按 URL 取"（cloud_media_service_fetch）。没有这一层，表情包永远到不了屏。
MEDIA_DIR = Path(CONFIG["astrbot_attachments"])
MEDIA_SUFFIX = {".png", ".jpg", ".jpeg", ".gif", ".webp", ".bmp",
                ".wav", ".mp3", ".m4a", ".aac", ".opus"}


@app.get("/media/{name}")
async def media(name: str):
    safe = Path(name).name                      # 挡 ../ 穿越
    if safe != name or Path(safe).suffix.lower() not in MEDIA_SUFFIX:
        raise HTTPException(status_code=400, detail="bad media name")
    for d in (MEDIA_DIR, Path(CONFIG["static_dir"])):
        p = d / safe
        if p.is_file():
            return FileResponse(p)
    raise HTTPException(status_code=404, detail="media not found")


def safe_name(sid: str, suffix: str = "") -> str:
    """session_id / attachment_id 只允许 [A-Za-z0-9_.-]，挡路径穿越。"""
    base = re.sub(r"[^A-Za-z0-9_.-]", "_", sid or "dev")
    return base + suffix

# ---------------------------------------------------------------- 会话表
# session_id -> {ws, sid, connected_at}
SESSIONS: dict[str, dict] = {}
START_TS = time.time()

# ---------------------------------------------------------------- AstrBot provider 复用
def load_astrbot_providers() -> dict:
    """从 AstrBot 主配置读已配好的 TTS/STT provider（同机，直接读文件）。"""
    out = {"tts": None, "stt": None}
    try:
        cfg = json.loads(open(ASTRBOT_CFG_PATH, encoding="utf-8-sig").read())
    except Exception as exc:  # noqa: BLE001
        log.warning("读 AstrBot 配置失败: %s", exc)
        return out
    for p in cfg.get("provider", []):
        ptype = p.get("provider_type", "")
        if ptype == "text_to_speech" and p.get("enable"):
            out["tts"] = {
                "api_key": p.get("api_key", ""),
                "model": p.get("model", "qwen-audio-3.1-tts-flash"),
                "voice": p.get("voice", ""),
                "instruction": p.get("tts_instruction", "") or "",
                "format": p.get("format", "wav"),
                "sample_rate": int(p.get("sample_rate", 24000) or 24000),
                "timeout": int(p.get("timeout", 60) or 60),
            }
        if ptype == "speech_to_text" and p.get("enable"):
            out["stt"] = {
                "api_key": p.get("api_key", ""),
                "api_base": (p.get("api_base") or "").rstrip("/"),
                "model": p.get("model", ""),
                "timeout": int(p.get("timeout", 60) or 60),
            }
    return out

PROVIDERS = load_astrbot_providers()
log.info("TTS provider: %s", "OK " + (PROVIDERS["tts"] or {}).get("model", "") if PROVIDERS["tts"] else "未配置(tts_enabled=%s)" % CONFIG["tts_enabled"])
log.info("STT provider: %s", "OK " + (PROVIDERS["stt"] or {}).get("model", "") if PROVIDERS["stt"] else "未配置(asr_enabled=%s)" % CONFIG["asr_enabled"])

# ---------------------------------------------------------------- 工具
def pcm16_to_wav(pcm: bytes, sample_rate: int = 16000) -> bytes:
    """16k/mono/s16 裸 PCM → 标准 WAV。"""
    buf = io.BytesIO()
    with wave.open(buf, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(sample_rate)
        w.writeframes(pcm)
    return buf.getvalue()


def normalize_wav(raw: bytes) -> bytes:
    """把流式 WAV（长度占位、FF FF 标记）重写成标准 PCM WAV（照 AstrBot qwen_audio_tts）。"""
    if len(raw) < 44 or raw[:4] != b"RIFF":
        return raw
    pos = 12
    fmt = b""
    data = None
    while pos + 8 <= len(raw):
        cid = raw[pos : pos + 4]
        clen = struct.unpack("<I", raw[pos + 4 : pos + 8])[0]
        body = raw[pos + 8 :]
        if cid == b"data":
            if clen == 0 or clen == 0xFFFFFFFF or clen > len(body) or (clen & 0xFFFF) == 0xFFFE:
                data = body
            else:
                data = body[:clen]
            break
        if cid == b"fmt ":
            fmt = raw[pos : pos + 8 + clen]
        pos += 8 + clen + (clen & 1)
    if data is None or not fmt:
        return raw
    clean = bytearray()
    i = 0
    while i < len(data):
        b = data[i]
        if b == 0xFF and i + 1 < len(data):
            i += 2
            continue
        clean.append(b)
        i += 1
    clean = bytes(clean)
    if len(clean) % 2:
        clean += b"\x00"
    fmt_body = fmt[8:]
    channels, rate, bits = struct.unpack("<H", fmt_body[2:4])[0], struct.unpack("<I", fmt_body[4:8])[0], struct.unpack("<H", fmt_body[14:16])[0]
    if (len(clean) * 8) // max(1, channels * max(1, bits)) < 100:
        return raw
    out = bytearray()
    out += b"RIFF" + struct.pack("<I", 36 + len(clean)) + b"WAVE"
    out += fmt[:8] + fmt[8:] + b"data" + struct.pack("<I", len(clean)) + clean
    return bytes(out)


TTS_MAX_CHARS = 200


def tts_shorten(text: str) -> str:
    """TTS 前的长度闸。

    ★ 为什么必须有：AstrBot 偶尔会返回超长文本（思维链泄漏时一度 7.5 MB 音频，
    设备端表现为"念了四分钟不停"）。这里按句子边界截到 ~200 字：**文字仍是
    全文**（设备气泡可滚动），只是不把整篇念出来。
    """
    t = (text or "").strip()
    if len(t) <= TTS_MAX_CHARS:
        return t
    cut = t[:TTS_MAX_CHARS]
    for sep in ("。", "！", "？", "\n", "…", "；", "，", ","):
        i = cut.rfind(sep)
        if i > TTS_MAX_CHARS // 2:
            return cut[: i + 1]
    return cut


# ---------------------------------------------------------------- 流式 TTS
# ★ 2026-11-11 为什么要流式（实测数据）：
#   整段合成 = POST 等待 1417ms（长句 3.2s）→ 落盘 → 设备再来下载，首声要等
#   1.4~3.2s；而 DashScope 支持 SSE（`X-DashScope-SSE: enable`），首个音频块
#   704ms 就到，经 lame 管道输出 MP3 首字节 745ms。⇒ 首响省 ~0.7~2.4s。
#   `parameters.stream=true` 单独无效，必须带 SSE 头（已实测）。
#
# 流程：设备 GET /tts/<tok>.mp3 → 网关 SSE 拉 PCM(24k/mono/16bit) → lame stdin
#       → MP3(48kbps) 分块 chunked 下发 → 设备边下边播（与静态 MP3 同一解码路径）。
TTS_STREAM_TTL = 180        # 令牌寿命：设备要在这个时间内来取（正常 <1s）
_tts_streams: dict[str, tuple[float, str]] = {}

# ★ 复用同一条到 DashScope 的 TLS 连接：每次新建 ClientSession 都要重新
#   握手（实测 100~200 ms），而 TTS 是"每句话一次"，这笔开销直接落在首响上。
_tts_session: aiohttp.ClientSession | None = None


def _get_tts_session() -> aiohttp.ClientSession:
    global _tts_session
    if _tts_session is None or _tts_session.closed:
        _tts_session = aiohttp.ClientSession(
            connector=aiohttp.TCPConnector(keepalive_timeout=90, limit=8))
    return _tts_session


def _tts_streams_prune() -> None:
    now = time.time()
    for k in [k for k, (ts, _) in _tts_streams.items() if now - ts > TTS_STREAM_TTL]:
        _tts_streams.pop(k, None)


async def _sse_pcm_chunks(text: str):
    """DashScope SSE → 裸 PCM 分块（已剥掉首块 WAV 头）。"""
    p = PROVIDERS["tts"]
    url = "https://dashscope.aliyuncs.com/api/v1/services/audio/tts/SpeechSynthesizer"
    payload = {
        "model": p["model"],
        "input": {
            "text": text,
            "voice": p["voice"],
            "format": p["format"],
            "sample_rate": p["sample_rate"],
        },
    }
    if p.get("instruction"):
        payload["input"]["instruction"] = p["instruction"]
    headers = {"Authorization": f"Bearer {p['api_key']}",
               "Content-Type": "application/json",
               "X-DashScope-SSE": "enable"}
    timeout = aiohttp.ClientTimeout(total=p["timeout"], sock_read=15)
    session = _get_tts_session()
    resp = None
    try:
        resp = await session.post(url, json=payload, headers=headers, timeout=timeout)
        ctype = resp.headers.get("Content-Type", "")
        if resp.status != 200 or "event-stream" not in ctype:
            body = await resp.text()
            raise RuntimeError(f"TTS SSE HTTP {resp.status}: {body[:200]}")
        buf = b""
        head = b""
        stripped = False
        async for chunk in resp.content.iter_any():
            buf += chunk
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                line = line.strip()
                if not line.startswith(b"data:"):
                    continue
                try:
                    obj = json.loads(line[5:].strip() or b"{}")
                except Exception:  # noqa: BLE001  心跳/非 JSON 事件直接跳过
                    continue
                d = ((obj.get("output") or {}).get("audio") or {}).get("data")
                if not d:
                    continue
                pcm = base64.b64decode(d)
                if not stripped:
                    # 首块带 RIFF 头，其后全是裸 PCM；头可能跨块，先攒再剥
                    head += pcm
                    i = head.find(b"data")
                    if i < 0:
                        if len(head) > (1 << 20):
                            raise RuntimeError("TTS 流头部异常")
                        continue
                    pcm = head[i + 8:]
                    head = b""
                    stripped = True
                if pcm:
                    yield pcm
        if not stripped:
            raise RuntimeError("TTS 流无音频数据")
    finally:
        if resp is not None:
            resp.close()
        # 不关 session：连接池留给下一句复用（见 _get_tts_session）


async def _mp3_chunks(first: bytes, rest):
    """PCM → lame(raw) → MP3 分块；边喂边取，避免 lame 攒满输出。"""
    rate_khz = max(8, int(PROVIDERS["tts"].get("sample_rate", 24000)) // 1000)
    proc = await asyncio.create_subprocess_exec(
        "lame", "--quiet", "-r", "-s", str(rate_khz), "--bitwidth", "16",
        "-m", "m", "-b", "48", "-", "-",
        stdin=asyncio.subprocess.PIPE,
        stdout=asyncio.subprocess.PIPE,
        stderr=asyncio.subprocess.PIPE)

    async def _feed():
        try:
            if first:
                proc.stdin.write(first)
                await proc.stdin.drain()
            async for pcm in rest:
                proc.stdin.write(pcm)
                await proc.stdin.drain()
        except Exception as exc:  # noqa: BLE001
            log.warning("TTS 流喂入中断: %s", exc)
        finally:
            try:
                proc.stdin.close()
            except Exception:  # noqa: BLE001
                pass

    feed = asyncio.create_task(_feed())
    try:
        while True:
            chunk = await proc.stdout.read(4096)
            if not chunk:
                break
            yield chunk
    finally:
        if not feed.done():
            feed.cancel()
        try:
            await feed
        except (asyncio.CancelledError, Exception):  # noqa: BLE001
            pass
        if proc.returncode is None:
            try:
                proc.kill()
            except ProcessLookupError:
                pass
        await proc.wait()
        err = await proc.stderr.read()
        if err:
            log.info("lame: %s", err[:160])


@app.get("/tts/{name}")
async def tts_stream_endpoint(name: str):
    """流式 TTS 出口。首包预取一次：失败则同步回退落盘文件，设备不会白等。"""
    tok = name[:-4] if name.endswith(".mp3") else name
    item = _tts_streams.get(tok)          # 不 pop：设备重试/重播同一 URL 仍可用
    if item is None:
        raise HTTPException(status_code=404, detail="tts token not found")
    text = item[1]
    gen = _sse_pcm_chunks(text)
    try:
        first = await gen.__anext__()
    except Exception as exc:  # noqa: BLE001
        log.warning("TTS 流式不可用，回退整段合成: %s", exc)
        await gen.aclose()
        url = await tts_synthesize_file(text)
        return FileResponse(Path(CONFIG["static_dir"]) / Path(url).name)
    log.info("TTS 流式开播 tok=%s text=%d字", tok, len(text))
    return StreamingResponse(_mp3_chunks(first, gen), media_type="audio/mpeg")


async def tts_synthesize(text: str) -> str:
    """TTS 入口：默认返回流式 URL（/tts/<tok>.mp3），设备 GET 时才真正合成。"""
    text = tts_shorten(text)
    p = PROVIDERS["tts"]
    if CONFIG.get("tts_stream", True) and p and p.get("format") == "wav":
        tok = uuid.uuid4().hex[:12]
        _tts_streams_prune()
        _tts_streams[tok] = (time.time(), text)
        return f"/tts/{tok}.mp3"
    return await tts_synthesize_file(text)


async def tts_synthesize_file(text: str) -> str:
    """整段合成 → 存 static → 返回 /static/xxx.mp3（非流式 + 流式失败回退）。

    AstrBot 原实现要点：data(base64) 为空时必须回退到 audio.url 下载模式。
    """
    text = tts_shorten(text)
    p = PROVIDERS["tts"]
    url = "https://dashscope.aliyuncs.com/api/v1/services/audio/tts/SpeechSynthesizer"
    payload = {
        "model": p["model"],
        "input": {
            "text": text,
            "voice": p["voice"],
            "format": p["format"],
            "sample_rate": p["sample_rate"],
        },
    }
    if p.get("instruction"):
        payload["input"]["instruction"] = p["instruction"]
    headers = {"Authorization": f"Bearer {p['api_key']}", "Content-Type": "application/json"}
    timeout = aiohttp.ClientTimeout(total=p["timeout"])
    async with aiohttp.ClientSession(timeout=timeout) as session:
        async with session.post(url, json=payload, headers=headers) as resp:
            body = await resp.text()
            if resp.status != 200:
                raise RuntimeError(f"TTS HTTP {resp.status}: {body[:200]}")
            data = json.loads(body)
            audio = (data.get("output") or {}).get("audio") or {}
            b64 = audio.get("data")
            if b64:
                raw = base64.b64decode(b64)
            elif audio.get("url"):
                async with session.get(audio["url"]) as r:
                    raw = await r.read()
            else:
                raise RuntimeError(f"TTS 无 data 也无 url: {body[:200]}")
            if not raw or len(raw) < 1000:
                raise RuntimeError("TTS 音频过小")
            if raw[:4] != b"RIFF":
                raise RuntimeError(f"TTS 非 WAV: {raw[:8]!r}")
            raw = normalize_wav(raw)
            fname = f"tts_{uuid.uuid4().hex[:12]}.{p['format']}"
            wav_path = Path(CONFIG["static_dir"], fname)
            wav_path.write_bytes(raw)
            # 2026-11-11 降码率：WAV 24k/mono/16bit = 48 KB/s，高于设备侧单连接
            #   下行上限（实测 24~34 KB/s，RTT 70ms + 25% 丢包），TTS 必卡。
            #   转 48 kbps MP3 ≈ 6 KB/s，留 4 倍余量；转码失败回退 WAV 不阻断播报。
            mp3_name = fname[:-4] + ".mp3"
            mp3_path = Path(CONFIG["static_dir"], mp3_name)
            try:
                subprocess.run(
                    ["lame", "--quiet", "-m", "m", "-b", "48", "--resample", "24",
                     "-t", str(wav_path), str(mp3_path)],
                    check=True, timeout=20, capture_output=True)
                wav_path.unlink(missing_ok=True)
                log.info("TTS 转码 MP3: %s -> %s (%d B)",
                         fname, mp3_name, mp3_path.stat().st_size)
                return f"/static/{mp3_name}"
            except Exception as exc:  # noqa: BLE001
                log.warning("TTS 转 MP3 失败，回退 WAV: %s", exc)
                return f"/static/{fname}"


MODE_MARK_RE = re.compile(
    r"(?:[\[【〔⟦]\s*MODE\s*:\s*(?:work|chat)\s*[\]】〕⟧]|MODE\s*:\s*(?:work|chat))", re.I)


def clean_reply_text(text: str) -> str:
    """清洗 AstrBot 回复：剥掉 ⟦MODE:xxx⟧ 模式标记，并去掉重复段。

    ★ 实测三种形态（2026-10-31 F58）：
      - `⟦MODE:chat⟧<正文>⟧<正文>`（标记夹在两次流式之间）；
      - `<正文><正文>`（整段各发一遍）；
      - `A + B + B`（**只有尾段重复**：工具调用后 AstrBot 会把最后一段
        再流式发一次；本次实测 "…给你翻！喏，给你了……（重复）"）。
    只按"前后半段相同"折叠，第三种完全漏掉 ⇒ 补一个"最长重复后缀"折叠。
    """
    t = MODE_MARK_RE.sub("", text or "").strip()
    n = len(t)
    if n >= 12 and n % 2 == 0 and t[: n // 2] == t[n // 2:]:
        t = t[: n // 2].strip()
        n = len(t)
    # 尾部 B+B：B 至少 10 字，从最长开始试，命中即剪掉后一份
    for k in range(n // 2, 9, -1):
        if t[n - 2 * k: n - k] == t[n - k:]:
            log.info("回复尾段重复 %d 字，已折叠", k)
            t = t[: n - k].strip()
            break
    return t


async def stt_transcribe(pcm: bytes, sample_rate: int = 16000) -> str:
    """OpenAI 兼容 /audio/transcriptions（复用 AstrBot 已配 STT provider）。"""
    p = PROVIDERS["stt"]
    ep = f"{p['api_base']}/audio/transcriptions"
    wav = pcm16_to_wav(pcm, sample_rate)
    headers = {"Authorization": f"Bearer {p['api_key']}"}
    timeout = aiohttp.ClientTimeout(total=p["timeout"])
    # 2026-11-11 SiliconFlow 的 /audio/transcriptions 实测会偶发 500（同一段
    #   音频重试即 200），原先单次失败就把整轮对话判 asr_failed。这里对 5xx/429
    #   做最多 3 次退避重试，4xx（参数/鉴权错）不重试直接抛。
    last = "STT 未执行"
    for attempt in range(3):
        data = aiohttp.FormData()
        data.add_field("file", wav, filename="audio.wav", content_type="audio/wav")
        data.add_field("model", p["model"])
        async with aiohttp.ClientSession(timeout=timeout) as session:
            async with session.post(ep, data=data, headers=headers) as resp:
                body = await resp.text()
                if resp.status == 200:
                    return (json.loads(body).get("text") or "").strip()
                last = f"STT HTTP {resp.status}: {body[:200]}"
                if resp.status < 500 and resp.status != 429:
                    break
        log.warning("STT 第 %d 次失败（%s），准备重试", attempt + 1, last)
        await asyncio.sleep(0.5 * (attempt + 1))
    raise RuntimeError(last)


# ---------------------------------------------------------------- AstrBot chat
# ---------------------------------------------------------------- 按句流水
# ★ 2026-11-11：整段 LLM 回复里，第一句往往 1~2 s 就吐完了，但老实现要等
#   全文 + 整段 TTS 才开始出声。这里在 SSE 增量上切句，句子一到就合成下发，
#   设备端用 TTS 播放队列保证"多段不互相打断"。
_SENT_END = "。！？!?…\n"
_SENT_SOFT = "，,；;：:、"


def pop_sentences(buf: str) -> tuple[list[str], str]:
    """从累积增量里切出可开播的句子；返回 (句子列表, 剩余尾巴)。

    硬句末（。！？…）优先；太短的句子（"好。"）与下一句合并，避免一段语音
    只有两个字、白白多付一次 HTTP+解码启动（每段约 0.3~0.5 s 静默）。
    没有标点但已经很长时按软停顿（，、；）切，避免一句话憋到几十秒。
    """
    out: list[str] = []
    start = 0
    for i, ch in enumerate(buf):
        if ch in _SENT_END:
            seg = buf[start:i + 1]
            if len(seg.strip()) >= 8:
                out.append(seg)
                start = i + 1
    rest = buf[start:]
    while len(rest) >= 40:
        cut = max(rest.rfind(c, 0, 40) for c in _SENT_SOFT)
        if cut <= 0:
            cut = 39
        out.append(rest[:cut + 1])
        rest = rest[cut + 1:]
    return out, rest


async def astrbot_chat(session_id: str, text: str,
                       media: list | None = None,
                       on_sentence=None) -> str:
    """纯文字聊天（单段 plain）。media 同 astrbot_chat_segments。"""
    return await astrbot_chat_segments(
        session_id, [{"type": "plain", "text": text}], media, on_sentence)


async def astrbot_file_upload(path: Path) -> str:
    """把本地图片 POST 到 AstrBot /api/v1/file（multipart，字段名 file），返回 attachment_id。"""
    url = f"{CONFIG['astrbot_base']}/api/v1/file"
    headers = {"Authorization": f"Bearer {CONFIG['astrbot_api_key']}"}
    form = aiohttp.FormData()
    form.add_field("file", path.read_bytes(), filename=path.name, content_type="image/jpeg")
    timeout = aiohttp.ClientTimeout(total=90)
    async with aiohttp.ClientSession(timeout=timeout) as session:
        async with session.post(url, data=form, headers=headers) as resp:
            body = await resp.text()
            if resp.status != 200:
                raise RuntimeError(f"AstrBot file HTTP {resp.status}: {body[:200]}")
            data = json.loads(body)
            # 兼容两种返回形态：{"attachment_id":..} 与 {"data":{"attachment_id":..}}
            aid = data.get("attachment_id") or (data.get("data") or {}).get("attachment_id")
            if not aid:
                raise RuntimeError(f"AstrBot file 无 attachment_id: {body[:200]}")
            log.info("AstrBot file OK %s -> %s", path.name, aid)
            return aid


async def astrbot_chat_segments(session_id: str, segments: list,
                                media: list | None = None,
                                on_sentence=None) -> str:
    """调 AstrBot /api/v1/chat，SSE 流式拼接 plain 增量（无 complete 帧，以连接关闭收尾）。

    segments 用 AstrBot 的消息段数组：文字 {"type":"plain"}，图片
    {"type":"image","attachment_id":...}（S9 裁决 5 的上行发图路径）。

    media: 传列表进来时，把云端下发的**非文字段**追加进去（("image"/"record", 文件名)）。
    ★ 以前只认 plain，图片与语音段被静默丢弃 —— 表情包"云端发了但屏幕没动静"
      的根因就在这里（F58）。
    """
    url = f"{CONFIG['astrbot_base']}/api/v1/chat"
    headers = {
        "Authorization": f"Bearer {CONFIG['astrbot_api_key']}",
        "Content-Type": "application/json",
    }
    payload = {
        "username": "xiao1",
        "session_id": session_id,
        "message": segments,
        "enable_streaming": True,  # ★ 必须 JSON true（字符串 true 会被拒）
    }
    text = " ".join(x.get("text", "") for x in segments if x.get("type") == "plain")
    log.info("AstrBot << %s | %s%s", session_id, text[:80],
             " [image]" if any(x.get("type") == "image" for x in segments) else "")
    # ★ 150 s：表情包那条路要跑语义检索 + 翻网盘，实测 36~41 s；
    #   首次建索引超过 90 s（旧值），会先超时把好端端的一轮对话掐掉（F58）。
    timeout = aiohttp.ClientTimeout(total=150)
    pieces: list[str] = []
    acc = ""            # 已收正文（用于识别 AstrBot 的"整段重播"事件）
    dup_n = 0
    sent_buf = ""       # 仅 on_sentence 用：尚未成句的尾巴
    reasoning_n = 0
    tool_n = 0
    async with aiohttp.ClientSession(timeout=timeout) as session:
        async with session.post(url, json=payload, headers=headers) as resp:
            if resp.status != 200:
                body = await resp.text()
                raise RuntimeError(f"AstrBot HTTP {resp.status}: {body[:200]}")
            async for line in resp.content:
                line = line.decode("utf-8", "ignore").strip()
                if not line.startswith("data:"):
                    continue
                raw = line[5:].strip()
                if not raw:
                    continue
                try:
                    evt = json.loads(raw)
                except Exception:  # noqa: BLE001
                    continue
                if evt.get("type") == "plain":
                    # ★★ chain_type 有三种"非正文"：reasoning（思维链）、
                    #   tool_call / tool_call_result（工具调用 JSON）。
                    #   只滤 reasoning 的话，工具调用的原始 JSON 会被当正文
                    #   拼进回复里（F58 实测 SSE 里 17 条 tool_call）。
                    ct = (evt.get("chain_type") or "").lower()
                    if ct == "reasoning":
                        reasoning_n += 1
                        continue
                    if ct in ("tool_call", "tool_call_result"):
                        tool_n += 1
                        continue
                    piece = evt.get("data") or ""
                    # ★ 实测（2026-11-11）：一些回合在增量 delta 之后，还会再推
                    #   一条"整段正文"的 plain（streaming=False，len 几十字）。
                    #   老逻辑全靠 clean_reply_text 事后去重，所以看不出问题；
                    #   但按句流水会把这整段**再念一遍**。这里按"以已收正文开头"
                    #   识别并丢弃，从源头保证 pieces 只拼一份。
                    if len(piece) >= 8 and acc.startswith(piece[:8]):
                        dup_n += 1
                        continue
                    pieces.append(piece)
                    acc += piece
                    log.debug("AstrBot >> %s", piece[:60])
                    if on_sentence is not None:
                        sent_buf += piece
                        sents, sent_buf = pop_sentences(sent_buf)
                        for s in sents:
                            await on_sentence(s)
                elif evt.get("type") in ("image", "record"):
                    # data 形如 "[IMAGE]20261031201107556_33e6.png"（只有文件名）
                    raw = str(evt.get("data") or "")
                    fname = re.sub(r"^\[(IMAGE|RECORD|FILE|VIDEO)\]", "", raw).strip()
                    if fname and media is not None:
                        media.append((evt["type"], fname))
                        log.info("[%s] 云端 %s: %s", session_id, evt["type"], fname)
                elif evt.get("type") == "error":
                    raise RuntimeError(f"AstrBot 流错误: {evt.get('data')}")
    if on_sentence is not None and sent_buf.strip():
        await on_sentence(sent_buf.strip())     # 收尾：没有句末标点的最后一句
    # ★ 诊断：一眼看出 AstrBot 是"增量 delta"还是"增量 + 末尾整段快照"。
    #   后者会让按句流水把同一段话念两遍（len(pieces) 之和 ≈ 正文两倍）。
    log.info("[%s] AstrBot 流结束: %d 段, 共 %d 字, reasoning=%d tool=%d dup=%d",
             session_id, len(pieces), sum(len(x) for x in pieces),
             reasoning_n, tool_n, dup_n)
    if reasoning_n:
        log.info("[%s] 丢弃思维链事件 %d 条", session_id, reasoning_n)
    if tool_n:
        log.info("[%s] 丢弃工具调用事件 %d 条", session_id, tool_n)
    text_out = clean_reply_text("".join(pieces))
    log.info("AstrBot >> %s | %s", session_id, text_out[:80])
    return text_out


# ---------------------------------------------------------------- 下行分发
async def reply_text(ws: WebSocket, text: str) -> None:
    await ws.send_text(json.dumps({"type": "text", "text": text}, ensure_ascii=False))


async def send_media(ws: WebSocket, media: list | None) -> None:
    """把云端下发的图片段转成设备认的 image 帧（表情包/生图都走这里）。

    ★ 只转 image：record 是 AstrBot 自己合成的 TTS，与网关侧百炼 TTS 重复，
      下发了会"一句话两个声音"，所以这里刻意跳过（F58）。
    """
    if not media:
        return
    host = ws.headers.get("host") or f"120.76.230.17:{CONFIG['port']}"
    for kind, name in media:
        if kind != "image":
            continue
        if not name.startswith("http"):
            # 本地 attachments 文件：先归一化成设备端能解码的 baseline JPEG（v0.8.1）。
            # 云端表情包常见渐进式 JPEG / >1M 像素大图 / PNG —— 直接下发必被
            # 设备丢弃（2026-10-31 实测 "exceeds pixel cap" / "Only baseline-DCT"）。
            norm = normalize_image(name)
            if norm:
                name = norm
        url = name if name.startswith("http") else f"http://{host}/media/{name}"
        await ws.send_text(json.dumps(
            {"type": "image", "url": url, "caption": ""}, ensure_ascii=False))
        log.info("media -> %s", url)


# -------------------------------------------------------- 图片归一化（v0.8.1）
# 设备端硬限制（cloud_media_service.h）：baseline JPEG、≤1M 像素、≤1200KB。
#
# ★ 2026-11-10 下调 1024*1024 -> 320*240（实机反馈调优）：
#   设备端头像框只有 288x200（pet_overlay.c，LV_IMAGE_ALIGN_CONTAIN），
#   1024x1024 的图进来要每帧软件缩放 100 万像素 ⇒ 对话期卡顿。
#   320*240=76800 像素：传输/解码/内存/渲染全降到 1/13，肉眼无差。
#   ★ 修改此值后必须清掉 <stem>__n.jpg 缓存（下面的早退分支会复用旧尺寸文件）。
CIMG_PIXEL_CAP = 320 * 240
CIMG_BYTES_CAP = 1150 * 1024        # 留 50KB 余量（设备端 1200KB 硬闸）


def normalize_image(name: str) -> str | None:
    """把云端下发的图片文件归一化成设备端 JPEG 解码器能吃的 baseline 文件。

    返回可直接拼 /media/ URL 的文件名；无法处理返回 None（调用方原样下发，
    设备端自会拒绝并留下日志）。结果缓存在 <stem>__n.jpg：源文件没变就复用。
    """
    src = MEDIA_DIR / name
    if not src.is_file():
        return None
    dst = src.with_name(src.stem + "__n.jpg")
    try:
        if dst.is_file() and dst.stat().st_mtime >= src.stat().st_mtime:
            return dst.name            # 已归一化且不旧于源：直接复用
        from PIL import Image
        with Image.open(src) as im:
            im.load()                  # GIF/WebP 动图取首帧
            # ★ 2026-11-10 二轮：设备端硬件 JPEG 解码器要求宽高都是 8 的倍数
            #   （实机日志 `jpeg.decoder: Picture sizes not divisible by 8 are
            #    not supported`）。之前归一化输出 277x277 / 320x239，一批图解码
            #   失败；而云端每轮回复是「先图片后 TTS」，解码失败与 TTS 起播重叠，
            #   抢 CPU / 带宽。这里把早退条件和缩放目标都对齐到 8。
            def _align8(v):
                return max(8, (int(v) // 8) * 8)
            w, h = im.size
            compliant = (w % 8 == 0 and h % 8 == 0
                         and w * h <= CIMG_PIXEL_CAP
                         and src.stat().st_size <= CIMG_BYTES_CAP)
            if (im.format == "JPEG" and not im.info.get("progressive")
                    and compliant):
                return src.name        # 本来就合规：不重编码，省 CPU
            if not compliant:
                scale = min(1.0, (CIMG_PIXEL_CAP / (w * h)) ** 0.5)
                nw, nh = _align8(w * scale), _align8(h * scale)
                if (nw, nh) != (w, h):
                    im = im.resize((nw, nh))
            if im.mode != "RGB":
                im = im.convert("RGB")
            im.save(dst, "JPEG", quality=85, progressive=False)
        log.info("image normalized: %s -> %s (%dx%d)", name, dst.name,
                 *Image.open(dst).size)
    except Exception as exc:  # noqa: BLE001
        log.warning("normalize %s failed: %s", name, exc)
        return None
    return dst.name


async def reply_with_tts(ws: WebSocket, text: str, media: list | None = None) -> None:
    """文字先于语音（P4 原则）：先 text，再 speaking → audio URL → idle。

    图片（表情包）排在文字之后、语音之前 —— 先看得见，再听得着。
    """
    await reply_text(ws, text)
    await send_media(ws, media)
    if not CONFIG["tts_enabled"] or not PROVIDERS["tts"]:
        return
    try:
        await ws.send_text(json.dumps({"type": "emotion", "name": "speaking"}, ensure_ascii=False))
        audio_url = await tts_synthesize(text)
        await ws.send_text(json.dumps({"type": "audio", "url": audio_url, "duration_ms": 0}, ensure_ascii=False))
        await ws.send_text(json.dumps({"type": "emotion", "name": "idle"}, ensure_ascii=False))
        log.info("TTS OK %s", audio_url)
    except Exception as exc:  # noqa: BLE001
        log.warning("TTS 失败，降级纯文字: %s", exc)
        await ws.send_text(json.dumps({"type": "error", "code": "tts_failed", "message": str(exc)[:120]}, ensure_ascii=False))


# ---------------------------------------------------------------- 反向工具 relay
#
# ★ 为什么要有这一段（2026-10-31 实机实证）：
#   设备侧的 15 个 MCP 工具虽然还 attach 在 esp_mcp_engine 上，但 S9 已经把
#   "MCP over WS" 传输删掉了（裁决 D5' 方案 A：引擎空转）⇒ 云端 LLM 根本
#   不知道这些工具存在。于是用户说"打卡"时，模型只能**编一句**"记上了，今天
#   这格算你到"，设备端日志里没有任何 AI_PUNCH 调用。
#   而设备在 NAT 后面（192.168.10.x），文档 §10.2 写的"AstrBot 插件直接
#   requests.post(设备 IP)"物理上也不通。
#
#   ⇒ 唯一可行的反向通道就是那条**已经常连的 WS**：
#       网关 --{"type":"action","id":N,"name":"punch"}--> 设备
#       网关 <--{"type":"event","event":"action_result","id":N,...}-- 设备
#   网关拿到真实结论再回话，不再让模型幻觉"成功"。
#
#   P0 用"关键词意图快速路"（不花 token、不进 LLM、延迟 < 1 轮 TTS）；
#   同时保留 POST /action 给将来的 AstrBot 插件做 function-calling。

ACTION_SEQ = itertools.count(1)

# ★ 点歌成功的记账（session_id -> 时间戳）。
#   AstrBot 插件（astrbot_plugin_pet_device）调 /action 让设备起播后，LLM 还会
#   生成一句"行，放《晴天》"，网关照旧 TTS 的话立刻把音乐顶掉（设备端
#   audio_playback 后到先得）⇒ 10 秒内有过成功点播就只回文字。
MUSIC_OK_AT: dict = {}
MUSIC_TTS_GUARD_S = 10.0
PENDING_ACTIONS: dict = {}          # (session_id, req_id) -> asyncio.Future

ACTION_ALIASES = {
    "打卡": "punch",
    "打个卡": "punch",
    "签个到": "punch",
    "签到": "punch",
    "上班打卡": "punch",
    "拍照": "capture",
    "拍个照": "capture",
    "拍张照": "capture",
    "拍张照片": "capture",
    "拍一张": "capture",
    "照相": "capture",
    "自拍": "capture",
    "换壁纸": "wallpaper",
    "换个壁纸": "wallpaper",
    "换张壁纸": "wallpaper",
    "换一张壁纸": "wallpaper",
}

SONG_RE = re.compile(r"^(?:点歌|点一首|点首|点个歌|播放|放一首|放首|放一首歌|来一首|来首|唱一首|唱首|听)\s*(.*)$")

# 语音/口语前缀（"我要打卡""帮我拍张照"）先剥掉再匹配
FILLER_RE = re.compile(r"^(?:我要|我想|帮我|给我|麻烦你|麻烦|请|能不能|可以|现在)")


def _caps_tools(session_id: str) -> list:
    """该会话设备自述的能力表；设备没报过（或已断线）返回空。"""
    return (((SESSIONS.get(session_id) or {}).get("caps")) or {}).get("tools") or []


def match_intent(text: str, session_id: str = ""):
    """把用户话术映射成设备动作。返回 {'name':..,'args':{..}} 或 None。

    ★ 匹配优先级：**设备自述的别名** > 下面的硬编码兜底表。
      前者让"加动作只改固件"成立；后者只服务没升级的旧固件（不发 caps）。
    ★ 只做"确定性短语"，不做语义猜测：宁可漏给 LLM，也不要误触发打卡/拍照。
    """
    t = (text or "").strip().strip("。！？!?.,，、 ")
    if not t:
        return None
    for _ in range(2):                      # "我要帮我打卡" 这种叠词
        t2 = FILLER_RE.sub("", t).strip()
        if t2 == t:
            break
        t = t2
    if not t:
        return None

    # 1) 设备自述（别名按长度降序，避免"放首"抢在"放首歌"前面）
    for tool in _caps_tools(session_id):
        name = tool.get("name")
        aliases = [a for a in (tool.get("aliases") or "").split("|") if a]
        if not name or not aliases:
            continue
        aliases.sort(key=len, reverse=True)
        if tool.get("arg_mode") == "tail":
            for a in aliases:
                if t.startswith(a):
                    tail = t[len(a):].strip().strip("《》<>\"'“”‘’ ")
                    # v2：参数名由设备自述（音乐是 name，音量是 volume）
                    key = tool.get("arg_key") or "name"
                    args = {"__text": t}
                    if tail:
                        args[key] = tail
                    # ⚠ __text 是"整句原话"：像"大点声""小声点"这种别名会把
                    #   整句吃干净（tail 为空），设备端 do_volume 需要靠原话
                    #   判断"相对调大/调小"，光有参数值做不到。引擎只认自述
                    #   的属性，多余键忽略，塞进去是安全的。
                    return {"name": name, "args": args}
        elif t in aliases:
            return {"name": name, "args": {}}

    # 2) 兜底：老固件没报 caps
    if t in ACTION_ALIASES:
        return {"name": ACTION_ALIASES[t], "args": {}}
    m = SONG_RE.match(t)
    if m:
        song = m.group(1).strip().strip("《》<>\"'“”‘’ ")
        return {"name": "music", "args": ({"name": song} if song else {})}
    return None


async def run_action(session_id: str, ws: WebSocket, name: str, args: dict,
                     timeout: float = 45.0) -> dict:
    """下发 action 并等设备回 action_result。超时返回 ok=False。"""
    req_id = next(ACTION_SEQ)
    fut = asyncio.get_running_loop().create_future()
    key = (session_id, req_id)
    PENDING_ACTIONS[key] = fut
    try:
        await ws.send_text(json.dumps(
            {"type": "action", "id": req_id, "name": name, "args": args or {}},
            ensure_ascii=False))
        log.info("[%s] action >> %s #%d %s", session_id, name, req_id,
                 json.dumps(args or {}, ensure_ascii=False))
        res = await asyncio.wait_for(fut, timeout)
        if name == "music" and res.get("ok"):
            MUSIC_OK_AT[session_id] = time.time()
        log.info("[%s] action << %s #%d ok=%s data=%s", session_id, name, req_id,
                 res.get("ok"), (res.get("data") or "")[:80])
        return res
    except asyncio.TimeoutError:
        log.warning("[%s] action %s #%d 超时 %.0fs（设备没回话）",
                    session_id, name, req_id, timeout)
        return {"ok": False, "data": "设备没回话", "timeout": True}
    finally:
        PENDING_ACTIONS.pop(key, None)


def action_reply(name: str, args: dict, result: dict) -> str:
    """把设备结论转成一句人话（保持大肥鱼的嘴硬语气）。

    ★ 设备回的 `data` 已经是**中文整句**（打卡/拍照的失败文案由设备侧翻译，
    见 ai_action.c punch_to_zh）⇒ 失败时直接用它，不要再套"没盖成，"。
    """
    ok = bool(result.get("ok"))
    data = (result.get("data") or "").strip()
    song = (args or {}).get("name") or ""
    if name == "punch":
        return f"章盖上了 —— {data}" if ok else (data or "打卡没成")
    if name == "capture":
        return f"拍了，{data}" if ok else (data or "拍照没成")
    if name == "music":
        if ok:
            return f"行，放《{data}》。"
        if "INVALID_STATE" in data:
            return "先按一下录音键把我叫醒，再说歌名。"
        return f"放不了《{song}》：{data}" if song else (data or "放不了")
    if name == "wallpaper":
        return "换了张新的，抬头看看。" if ok else (data or "换不了")
    if name == "volume":
        return f"调到 {data} 了。" if ok else (data or "音量调不了")
    return data or name


async def handle_user_text(ws: WebSocket, session_id: str, text: str) -> None:
    """一句话的统一入口：先试确定性动作，不命中才进 LLM。"""
    intent = match_intent(text, session_id)
    if intent is not None:
        name = intent["name"]
        args = intent.get("args") or {}
        if name == "music" and not args.get("name"):
            await reply_with_tts(ws, "想听哪首？报个歌名。")
            return
        result = await run_action(session_id, ws, name, args)
        reply = action_reply(name, args, result)
        if name == "music" and result.get("ok"):
            # ★ P1：点歌**只回文字、不出 TTS**。否则"行，放《晴天》"这句 TTS
            #   会立刻把刚起播的音乐顶掉（设备端 audio_playback 后到先得）。
            await reply_text(ws, reply)
            return
        await reply_with_tts(ws, reply)
        return

    media: list = []
    # ★ 按句流水：LLM 一吐出完整句子就分配一个流式 TTS 令牌先下发，
    #   不等整段回复。设备端 TTS 队列保证多段顺序播放、互不打断。
    spoken = 0
    speaking = False
    said: list[str] = []        # 已下发的句子（兜底：上游重播时不再念第二遍）
    shown = ""                  # ★ §40：已随 audio 帧下发的文字（设备起播才显示）

    async def on_sentence(sent: str) -> None:
        nonlocal spoken, speaking, shown
        if not CONFIG["tts_enabled"] or not PROVIDERS["tts"]:
            return
        # 本轮刚点过歌 ⇒ 不再开口（TTS 一响会把音乐顶掉，同 P1 处理）
        if time.time() - MUSIC_OK_AT.get(session_id, 0) < MUSIC_TTS_GUARD_S:
            return
        if spoken >= TTS_MAX_CHARS:          # 与"只念前 200 字"的老策略一致
            return
        clean = clean_reply_text(sent).strip()
        if len(clean) < 2 or clean in said:
            return
        said.append(clean)
        spoken += len(clean)
        if not speaking:
            speaking = True
            await ws.send_text(json.dumps({"type": "emotion", "name": "speaking"},
                                          ensure_ascii=False))
        url = await tts_synthesize(clean)
        # ★ 2026-11-12 §40：这一句的原文跟着 audio 帧一起下发。设备不立即显示，
        #   而是把它跟这条 TTS 一起排队，等这句**真正起播**时才冒气泡 ⇒
        #   文字与声音同一刻出现（旧做法是整段 text 等 LLM 写完才发，慢 4~5 s）。
        await ws.send_text(json.dumps({"type": "audio", "url": url, "duration_ms": 0,
                                       "text": clean},
                                      ensure_ascii=False))
        shown += clean
        log.info("[%s] TTS 分句 %d字 -> %s", session_id, len(clean), url)

    answer = await chat_with_retry(
        session_id, text, media=media,
        on_sentence=on_sentence if CONFIG.get("tts_pipeline", True) else None)
    if not answer:
        await ws.send_text(json.dumps(
            {"type": "error", "code": "empty_reply", "message": "大肥鱼没吭声，再说一遍？"},
            ensure_ascii=False))
        return
    if speaking:
        # ★ §40：文字已经按句跟着音频走了，整段 reply_text 会再冒一个重复气泡。
        #   这里只补"没念到"的尾巴（超过 200 字被截断、或短句被跳过），且必须
        #   严格是 answer 的前缀延伸，对不上就宁可不补。
        rest = answer[len(shown):] if answer.startswith(shown) else ""
        rest = clean_reply_text(rest).strip()
        if len(rest) >= 2:
            await reply_text(ws, rest)
            log.info("[%s] 补发未念尾巴 %d 字", session_id, len(rest))
        await send_media(ws, media)
        await ws.send_text(json.dumps({"type": "emotion", "name": "idle"}, ensure_ascii=False))
        log.info("[%s] 按句流水完成，共 %d 字", session_id, spoken)
        return
    # ★ LLM 刚刚通过 pet_play_music 让设备起播 → 这句回复只出文字，
    #   否则 TTS 一响就把音乐顶掉（同 P1 的关键词快速路处理方式）。
    if time.time() - MUSIC_OK_AT.get(session_id, 0) < MUSIC_TTS_GUARD_S:
        log.info("[%s] 刚点过歌，本轮回复只发文字不 TTS", session_id)
        await reply_text(ws, answer)
        await send_media(ws, media)
        return
    await reply_with_tts(ws, answer, media)


async def chat_with_retry(session_id: str, text: str, attempts: int = 2,
                          media: list | None = None, on_sentence=None) -> str:
    """AstrBot 偶发被 workkit 插件重启（改配置→重启容器，约 20 s），
    表现为 Connection reset / TransferEncodingError。重试一次能救回大半。"""
    last: Exception | None = None
    for i in range(attempts):
        try:
            return await astrbot_chat(session_id, text, media, on_sentence)
        except Exception as exc:  # noqa: BLE001
            last = exc
            log.warning("[%s] AstrBot 第 %d/%d 次失败: %s", session_id, i + 1, attempts, exc)
            if i + 1 < attempts:
                await asyncio.sleep(1.5)
                on_sentence = None      # 重试时不再分句：避免同一句念两遍
    assert last is not None
    raise last


# ---------------------------------------------------------------- WS 处理
async def handle_image_req(ws: WebSocket, session_id: str, msg: dict) -> None:
    """设备"拍照问"：本地原图 → AstrBot /api/v1/file → 消息段带 image → Qwen-VL 看图。"""
    aid = msg.get("attachment_id") or ""
    question = (msg.get("text") or "").strip() or "请描述这张照片"
    path = UPLOAD_DIR / safe_name(aid)
    if not aid or not path.is_file():
        log.warning("[%s] image_req 找不到附件: %r", session_id, aid)
        await ws.send_text(json.dumps({"type": "error", "code": "image_missing",
                                       "message": "照片没收到，请重拍"}, ensure_ascii=False))
        return
    try:
        remote_aid = await astrbot_file_upload(path)
        segments = [{"type": "plain", "text": question},
                    {"type": "image", "attachment_id": remote_aid}]
        answer = await astrbot_chat_segments(session_id, segments)
        if not answer:
            await ws.send_text(json.dumps({"type": "error", "code": "empty_reply",
                                           "message": "没看懂这张图，再拍一张？"}, ensure_ascii=False))
            return
        await reply_with_tts(ws, answer)
    except Exception as exc:  # noqa: BLE001
        log.error("[%s] image_req 失败: %s", session_id, exc)
        await ws.send_text(json.dumps({"type": "error", "code": "vision_failed",
                                       "message": str(exc)[:120]}, ensure_ascii=False))


async def _safe_handle(ws: WebSocket, session_id: str, msg: dict) -> None:
    """后台任务入口：异常不能冒到 asyncio 的 "Task exception was never retrieved"。"""
    try:
        await handle_message(ws, session_id, msg)
    except WebSocketDisconnect:
        pass
    except Exception as exc:  # noqa: BLE001
        log.error("[%s] handle_message 异常: %s", session_id, exc)


async def handle_message(ws: WebSocket, session_id: str, msg: dict) -> None:
    mtype = msg.get("type")
    log.info("[%s] rx type=%s", session_id, mtype)

    if mtype == "text":
        text = (msg.get("text") or "").strip()
        if not text:
            return
        if msg.get("role") == 0:
            # 设备不会发 role=0（那是网关回显 ASR 用的方向）；收到就丢，防回环。
            log.info("[%s] 忽略 role=0 的 text（回显方向不对）", session_id)
            return
        try:
            await handle_user_text(ws, session_id, text)
        except Exception as exc:  # noqa: BLE001
            log.error("text 链路失败: %s", exc)
            await ws.send_text(json.dumps({"type": "error", "code": "chat_failed", "message": str(exc)[:120]}, ensure_ascii=False))

    elif mtype == "pcm":
        if not CONFIG["asr_enabled"] or not PROVIDERS["stt"]:
            await ws.send_text(json.dumps({"type": "error", "code": "asr_disabled", "message": "ASR 未启用"}, ensure_ascii=False))
            return
        try:
            pcm = base64.b64decode(msg.get("data") or "")
            duration = len(pcm) / 2 / 16000
            max_sec = CONFIG["max_pcm_seconds"]
            if duration > max_sec:
                pcm = pcm[: int(max_sec * 2 * 16000)]
            log.info("[%s] pcm %d bytes (%.2fs)", session_id, len(pcm), duration)
            # ★ 先回一个"思考中"：ASR+LLM+TTS 实测要 9~18 s，这段时间设备侧
            #   如果没有任何下行，用户看到的就是"说完没反应"（2026-10-31 实测踩到）。
            await ws.send_text(json.dumps({"type": "emotion", "name": "thinking"}, ensure_ascii=False))
            text = await stt_transcribe(pcm, int(msg.get("sample_rate", 16000)))
            if not text:
                await ws.send_text(json.dumps({"type": "error", "code": "asr_failed", "message": "没听清，请再说一遍"}, ensure_ascii=False))
                return
            log.info("[%s] ASR >> %s", session_id, text)
            # ★ 回显识别结果（设备 role=0 → "我"的气泡）。没有它，答非所问时
            #   根本分不清是 ASR 听错还是模型跑偏 —— 排查成本极高。
            await ws.send_text(json.dumps({"type": "text", "role": 0, "text": text},
                                          ensure_ascii=False))
            await handle_user_text(ws, session_id, text)
        except Exception as exc:  # noqa: BLE001
            log.error("pcm 链路失败: %s", exc)
            await ws.send_text(json.dumps({"type": "error", "code": "asr_failed", "message": str(exc)[:120]}, ensure_ascii=False))

    elif mtype == "event":
        ev = msg.get("event", "")
        if ev == "action_result":
            # 设备执行完动作的回执：唤醒 run_action 的 future
            req_id = msg.get("id")
            fut = PENDING_ACTIONS.get((session_id, req_id))
            if fut is not None and not fut.done():
                fut.set_result({"ok": bool(msg.get("ok")),
                                "data": msg.get("data") or "",
                                "name": msg.get("name") or ""})
            else:
                log.info("[%s] action_result #%s 无人等待（已超时）", session_id, req_id)
        elif ev == "barge_in":
            log.info("[%s] barge_in（v1：仅记录，TTS 任务继续为并发放置）", session_id)
        elif ev == "status":
            log.info("[%s] status: %s", session_id, json.dumps(msg.get("data", {}), ensure_ascii=False)[:120])
        else:
            log.info("[%s] event=%s", session_id, ev)

    elif mtype == "caps":
        # 设备自述能力表（连上就报一次）。存起来供 AstrBot 插件动态注册工具，
        # 这样"设备会干什么"的唯一真相在固件里，云端不再硬编码动作名。
        tools = msg.get("tools") or []
        SESSIONS[session_id]["caps"] = {
            "model": msg.get("model") or "",
            "tools": tools,
            "at": time.time(),
        }
        names = ",".join(str(t.get("name", "?")) for t in tools)
        log.info("[%s] caps: %d tools [%s] model=%s",
                 session_id, len(tools), names, msg.get("model"))

    elif mtype == "image_req":
        # 设备拍照 → POST /upload/{sid} → 这里带 attachment_id 来（S9 裁决 5）
        await handle_image_req(ws, session_id, msg)

    else:
        log.warning("[%s] 未知消息类型: %s", session_id, mtype)


@app.websocket("/ws/{session_id}")
async def ws_endpoint(ws: WebSocket, session_id: str):
    await ws.accept()
    SESSIONS[session_id] = {"ws": ws, "sid": session_id, "connected_at": time.time()}
    log.info("[%s] connected, total=%d", session_id, len(SESSIONS))
    # 连接即下发命令表（R4：避免插件命令掉进闲聊）
    await ws.send_text(json.dumps({
        "type": "system", "cmd": "command_table", "list": CONFIG["command_table"],
    }, ensure_ascii=False))
    try:
        while True:
            raw = await ws.receive_text()
            # ★ 每帧上行都留一行：排查"设备说发了、网关没反应"时，
            #   这行能立刻区分"帧没到" / "到了但不是 JSON" / "到了且已处理"。
            #   大帧只打头部 90 字符（pcm 的 base64 正文没有诊断价值）。
            if len(raw) <= 200:
                log.info("[%s] rx %d ch: %s", session_id, len(raw), raw)
            else:
                log.info("[%s] rx %d ch: %.90s ...", session_id, len(raw), raw)
            for line in raw.splitlines():
                line = line.strip()
                if not line:
                    continue
                try:
                    msg = json.loads(line)
                except Exception:  # noqa: BLE001
                    log.warning("[%s] 非 JSON 行: %.80s", session_id, line)
                    continue
                # ★ 必须并发处理：一条 text 回合里 run_action 会等设备回
                #   action_result，如果这里串行 await，收包循环被占住 ⇒
                #   action_result 永远读不到 ⇒ 每次动作都超时（死锁）。
                asyncio.create_task(_safe_handle(ws, session_id, msg))
    except WebSocketDisconnect:
        pass
    finally:
        SESSIONS.pop(session_id, None)
        log.info("[%s] disconnected, total=%d", session_id, len(SESSIONS))


# ---------------------------------------------------------------- 设备上行图片
@app.post("/upload/{session_id}")
async def upload_image(session_id: str, request: Request):
    """设备拍照后把**原始字节**POST 上来（Content-Type: image/jpeg）。

    返回 {"attachment_id": "<文件名>"}，设备再走 WS 上行
    {"type":"image_req","attachment_id":...} 触发看图（S9 裁决 5）。
    """
    body = await request.body()
    if not body:
        raise HTTPException(status_code=400, detail="空请求体")
    if len(body) > MAX_UPLOAD_BYTES:
        raise HTTPException(status_code=413, detail=f"图片过大 {len(body)} B")
    aid = safe_name(session_id, f"_{uuid.uuid4().hex[:10]}.jpg")
    path = UPLOAD_DIR / aid
    path.write_bytes(body)
    # 只留最近 32 张，避免长期跑满磁盘（设备不会来删）
    try:
        files = sorted(UPLOAD_DIR.glob("*.jpg"), key=lambda f: f.stat().st_mtime, reverse=True)
        for old in files[32:]:
            old.unlink(missing_ok=True)
    except Exception:  # noqa: BLE001
        pass
    log.info("[%s] upload %u B -> %s", session_id, len(body), aid)
    return {"attachment_id": aid, "bytes": len(body)}


# ---------------------------------------------------------------- 记忆：事件切片（S10 P3/P4）
# 设备端"在线直推"的落点：raw body（audio/wav 或裸 PCM）→ ASR → 追加一行原始事件。
# ★ 目录可用 PET_MEMORY_DIR 覆盖；不可写时退到 tools/diag/memory（本地自测用）。
MEMORY_DIR = Path(os.environ.get("PET_MEMORY_DIR", "/opt/pet_memory"))
try:
    (MEMORY_DIR / "raw").mkdir(parents=True, exist_ok=True)
    (MEMORY_DIR / "audio").mkdir(parents=True, exist_ok=True)
    (MEMORY_DIR / "derived").mkdir(parents=True, exist_ok=True)
except OSError as _exc:  # noqa: BLE001
    log.warning("PET_MEMORY_DIR 不可写(%s)，退到本地 memory/", _exc)
    MEMORY_DIR = BASE_DIR / "memory"
    for _d in ("raw", "audio", "derived"):
        (MEMORY_DIR / _d).mkdir(parents=True, exist_ok=True)

RAW_DIR = MEMORY_DIR / "raw"
AUDIO_DIR = MEMORY_DIR / "audio"
SLICE_LOCK = asyncio.Lock()


def slice_day(ts: str) -> str:
    """从 ISO8601 里取 YYYYMMDD；缺失/非法则用服务器本地日期。"""
    m = re.match(r"(\d{4})-(\d{2})-(\d{2})", ts or "")
    if m:
        return f"{m.group(1)}{m.group(2)}{m.group(3)}"
    return time.strftime("%Y%m%d")


def find_event(raw_path: Path, slice_id: str):
    """返回 (是否存在, text)。只扫当天文件，量级可控。"""
    try:
        for line in raw_path.read_text(encoding="utf-8").splitlines():
            if not line.strip():
                continue
            ev = json.loads(line)
            if ev.get("id") == slice_id:
                return True, ((ev.get("asr") or {}).get("text") or "")
    except FileNotFoundError:
        return False, ""
    except Exception as exc:  # noqa: BLE001
        log.warning("读 raw 失败 %s: %s", raw_path, exc)
        return False, ""
    return False, ""


@app.post("/slice/{session_id}")
async def upload_slice(session_id: str, request: Request,
                       id: str = "", dur_ms: int = 0, ts: str = ""):
    """设备事件切片上行（ASR-only，不触发对话）。

    请求：raw body = WAV（推荐）或裸 PCM；query: id / dur_ms / ts(ISO8601)
    返回：{"ok":true,"id":..,"text":..,"duplicate":false,"bytes":n}
    幂等：同 id 已写进当天 raw ⇒ 直接回 ACK，不重复转写、不重复落盘。
    """
    body = await request.body()
    if not body:
        raise HTTPException(status_code=400, detail="空请求体")
    if len(body) > MAX_UPLOAD_BYTES:
        raise HTTPException(status_code=413, detail=f"切片过大 {len(body)} B")

    sid = safe_name(id or f"evt_{uuid.uuid4().hex[:12]}", "")
    day = slice_day(ts)
    raw_path = RAW_DIR / day / "events.jsonl"
    audio_path = AUDIO_DIR / day / f"{sid}.wav"

    async with SLICE_LOCK:
        found, old_text = find_event(raw_path, sid)
    if found:
        log.info("[%s] slice %s duplicate, skip", session_id, sid)
        return {"ok": True, "id": sid, "text": old_text, "duplicate": True, "bytes": len(body)}

    # 1) 转写（WAV 先剥头；不是 WAV 就当裸 PCM 16k/mono/s16）
    text = ""
    if CONFIG.get("asr_enabled", True):
        try:
            if body[:4] == b"RIFF":
                with wave.open(io.BytesIO(body), "rb") as wr:
                    pcm = wr.readframes(wr.getnframes())
                    rate = wr.getframerate()
            else:
                pcm, rate = body, 16000
            text = await stt_transcribe(pcm, rate)
        except Exception as exc:  # noqa: BLE001
            # 转写失败不算丢数据：音频照样落盘，夜间轨会补算
            log.warning("[%s] slice %s ASR 失败: %s", session_id, sid, exc)

    # 2) 落盘（音频先写 .part 再 rename；jsonl 只追加）
    audio_path.parent.mkdir(parents=True, exist_ok=True)
    tmp = audio_path.with_suffix(".part")
    tmp.write_bytes(body)
    tmp.replace(audio_path)

    ev = {
        "id": sid,
        "ts": ts or time.strftime("%Y-%m-%dT%H:%M:%S+08:00"),
        "kind": "speech",
        "source": "mic.gate",
        "site": "desk",
        "dur_ms": int(dur_ms or 0),
        "audio": f"audio/{day}/{sid}.wav",
        "asr": {"text": text, "model": "SenseVoiceSmall", "pipeline": "online"},
        "session": safe_name(session_id, ""),
        "schema": 1,
    }
    raw_path.parent.mkdir(parents=True, exist_ok=True)
    async with SLICE_LOCK:
        # 双检：并发重传时只让第一条写进去
        found2, _ = find_event(raw_path, sid)
        if not found2:
            with open(raw_path, "a", encoding="utf-8") as fp:
                fp.write(json.dumps(ev, ensure_ascii=False) + "\n")
                fp.flush()
                os.fsync(fp.fileno())

    log.info("[%s] slice %s %u B %dms -> %s", session_id, sid, len(body),
             int(dur_ms or 0), (text[:40] + "…") if len(text) > 40 else text)
    return {"ok": True, "id": sid, "text": text, "duplicate": False, "bytes": len(body)}


# ---------------------------------------------------------------- 记忆：查询（S10 P6）
def _iter_days(date_from: str, date_to: str):
    """把 YYYY-MM-DD / YYYYMMDD 的闭区间展开成天列表（最多 31 天）。"""
    from datetime import date, datetime, timedelta
    def parse(s: str) -> date:
        s = (s or "").replace("-", "")
        if len(s) == 8:
            return datetime.strptime(s, "%Y%m%d").date()
        return date.today()
    a, b = parse(date_from), parse(date_to)
    if b < a:
        a, b = b, a
    n = (b - a).days
    if n > 31:
        a = b - timedelta(days=31)
    out = []
    while a <= b:
        out.append(a.strftime("%Y%m%d"))
        a += timedelta(days=1)
    return out


def load_day_events(day: str) -> list:
    """读一天 raw，并把 annotation 合并成覆盖值（原始行不改）。"""
    path = RAW_DIR / day / "events.jsonl"
    if not path.is_file():
        return []
    rows = []
    for line in path.read_text(encoding="utf-8").splitlines():
        if not line.strip():
            continue
        try:
            rows.append(json.loads(line))
        except Exception:  # noqa: BLE001
            continue
    by_id = {r.get("id"): r for r in rows if r.get("kind") != "annotation"}
    for r in rows:
        if r.get("kind") == "annotation" and r.get("target") in by_id and r.get("field"):
            tgt = by_id[r["target"]]
            tgt.setdefault("_ann", {})[r["field"]] = r.get("value")
    return [r for r in rows if r.get("kind") != "annotation"]


@app.post("/memory/query")
async def memory_query(payload: dict):
    """给模型侧的唯一读入口（S10 D5）：结构化优先，返回带 built_from。

    入参：{type: commitments|person|day|search, person?, q?, date_from?, date_to?, limit?}
    出参：{ok, items:[{ts,kind,text,built_from}], stats:{events,speech_ms}}
    """
    qtype = (payload.get("type") or "day").strip()
    date_from = payload.get("date_from") or time.strftime("%Y-%m-%d")
    date_to = payload.get("date_to") or date_from
    limit = int(payload.get("limit") or 50)
    person = (payload.get("person") or "").strip()
    q = (payload.get("q") or "").strip()

    items, speech_ms = [], 0
    for day in _iter_days(date_from, date_to):
        for ev in load_day_events(day):
            text = ((ev.get("asr") or {}).get("text") or "")
            if ev.get("_ann", {}).get("asr.text"):
                text = ev["_ann"]["asr.text"]
            if ev.get("kind") == "speech":
                speech_ms += int(ev.get("dur_ms") or 0)
            if qtype == "person" and person:
                tags = ev.get("tags") or []
                if person not in text and f"person:{person}" not in tags:
                    continue
            if qtype == "search" and q and q not in text:
                continue
            items.append({
                "id": ev.get("id"),
                "ts": ev.get("ts"),
                "kind": ev.get("kind"),
                "text": text,
                "audio": ev.get("audio"),
                "built_from": [ev.get("id")],
            })
    items = items[-limit:]
    return {
        "ok": True,
        "type": qtype,
        "range": [date_from, date_to],
        "stats": {"events": len(items), "speech_ms": speech_ms},
        "items": items,
    }


# ---------------------------------------------------------------- 记忆：MCP resources 契约（S10 P6）
# 资源是"向内的数据"，工具是"向外的手"。这里把记忆维度做成 resources，
# 模型侧只保留**一条** pet_memory_query 工具（指向 /memory/query）：
#   · 加一个记忆维度 = 加一个 resource，工具表不变；
#   · AstrBot（或任何客户端）可以用 resources/read 直接读，不必改设备。
MEMORY_RESOURCES = [
    {
        "uri": "memory://events",
        "name": "事件流",
        "description": "按时间范围读原始事件（语音/annotation），每条带 built_from",
        "mimeType": "application/json",
        "params": {"date_from": "YYYY-MM-DD", "date_to": "YYYY-MM-DD", "q": "可选关键词"},
    },
    {
        "uri": "memory://person",
        "name": "人物视图",
        "description": "按人物过滤事件与承诺（tags/文本命中）",
        "mimeType": "application/json",
        "params": {"person": "称呼", "date_from": "YYYY-MM-DD", "date_to": "YYYY-MM-DD"},
    },
    {
        "uri": "memory://commitments",
        "name": "承诺库",
        "description": "夜间抽取出的承诺，含 due/status/built_from",
        "mimeType": "application/json",
        "params": {"date_from": "YYYY-MM-DD", "date_to": "YYYY-MM-DD"},
    },
    {
        "uri": "memory://day",
        "name": "日报",
        "description": "某天的统计与抽取结果（nightly/<day>.report.json）",
        "mimeType": "application/json",
        "params": {"date": "YYYYMMDD 或 YYYY-MM-DD"},
    },
]


@app.get("/memory/resources")
async def memory_resources():
    """resources/list：契约层。客户端按 uri 决定怎么读。"""
    return {"ok": True, "resources": MEMORY_RESOURCES}


@app.post("/memory/resources/read")
async def memory_resource_read(payload: dict):
    """resources/read：uri + params → 内容。返回 MCP 风格的 contents 数组。"""
    uri = (payload.get("uri") or "").strip()
    params = payload.get("params") or {}
    date_from = params.get("date_from") or time.strftime("%Y-%m-%d")
    date_to = params.get("date_to") or date_from

    if uri == "memory://commitments":
        out = []
        for day in _iter_days(date_from, date_to):
            p = MEMORY_DIR / "nightly" / f"{day}.report.json"
            if p.is_file():
                try:
                    out.extend(json.loads(p.read_text(encoding="utf-8")).get("commitments") or [])
                except Exception:  # noqa: BLE001
                    continue
        data = out
    elif uri == "memory://day":
        day = (params.get("date") or date_from).replace("-", "")
        p = MEMORY_DIR / "nightly" / f"{day}.report.json"
        if not p.is_file():
            raise HTTPException(status_code=404, detail=f"no report for {day}")
        data = json.loads(p.read_text(encoding="utf-8"))
    else:
        qtype = "person" if uri == "memory://person" else "search"
        body = await memory_query({**params, "type": qtype,
                                   "date_from": date_from, "date_to": date_to})
        data = body

    return {"ok": True,
            "contents": [{"uri": uri, "mimeType": "application/json",
                          "text": json.dumps(data, ensure_ascii=False)}]}


# ---------------------------------------------------------------- 插件主动推送
@app.post("/push")
async def push(payload: dict):
    """插件主动推：{session_id, text, emotion?, tts?}。返回送达状态。"""
    sid = payload.get("session_id")
    text = (payload.get("text") or "").strip()
    if not sid or not text:
        raise HTTPException(status_code=400, detail="session_id 与 text 必填")
    conn = SESSIONS.get(sid)
    if not conn:
        return {"delivered": False, "reason": "device_offline"}
    ws = conn["ws"]
    if payload.get("emotion"):
        await ws.send_text(json.dumps({"type": "emotion", "name": payload["emotion"]}, ensure_ascii=False))
    await reply_text(ws, text)
    if payload.get("tts", False):
        try:
            audio_url = await tts_synthesize(text)
            await ws.send_text(json.dumps({"type": "audio", "url": audio_url, "duration_ms": 0}, ensure_ascii=False))
        except Exception as exc:  # noqa: BLE001
            log.warning("push TTS 失败: %s", exc)
    return {"delivered": True}


# ---------------------------------------------------------------- 反向调用设备工具
@app.post("/action")
async def action_call(payload: dict):
    """给 AstrBot 插件用的 function-calling 入口（S9 §10.2 的正确形态）。

    插件侧（设备在 NAT 后面，所以打的是网关而不是设备）：

        requests.post("http://127.0.0.1:8081/action",
                      json={"session_id": "xz-s31-fc50", "name": "punch"}, timeout=60)

    网关经常连 WS 转发给设备，等 action_result 回来再返回真实结论。
    """
    sid = payload.get("session_id")
    name = (payload.get("name") or "").strip()
    if not sid or not name:
        raise HTTPException(status_code=400, detail="session_id 与 name 必填")
    conn = SESSIONS.get(sid)
    if not conn:
        return {"ok": False, "reason": "device_offline"}
    res = await run_action(sid, conn["ws"], name, payload.get("args") or {},
                           timeout=float(payload.get("timeout", 45)))
    return {"ok": bool(res.get("ok")), "data": res.get("data", ""),
            "timeout": bool(res.get("timeout"))}


@app.get("/caps")
async def device_caps(session_id: str = ""):
    """设备自述的能力表（AstrBot 插件启动 / 轮询时拉）。

    ★ 只认**还连着**的会话：设备断线后这里立刻返回空表，插件据此回落到
      内置默认清单，而不是拿一张过期表去下不可能完成的动作。

    返回形如：
        {"session_id":"xz-s31-fc50","online":true,"model":"ESP32-S31-Korvo-1",
         "tools":[{"name":"punch","label":"打卡","desc":"...","params":[],
                   "timeout_ms":45000}, ...]}
    """
    if session_id:
        caps = (SESSIONS.get(session_id) or {}).get("caps")
        if not caps:
            return {"session_id": session_id, "online": False, "tools": [],
                    "reason": "device_offline" if session_id not in SESSIONS else "no_caps_yet"}
        return {"session_id": session_id, "online": True, **caps}

    # 没指定会话：返回第一台报过 caps 的在线设备（单设备场景下的省事写法）
    for sid, v in SESSIONS.items():
        caps = v.get("caps")
        if caps:
            return {"session_id": sid, "online": True, **caps}
    return {"session_id": "", "online": False, "tools": [],
            "online_devices": list(SESSIONS.keys())}


# ---------------------------------------------------------------- 小应用（LLM 生成 Lua）
# 「一句话生成小应用」的云端半边：插件把 Lua 源码 POST 过来 → 这里落盘成
# 设备可下载的 URL → 再下发 miniapp_install 让设备去拉。
#
# ★ 动作名必须是 miniapp_install 而不是 self.miniapp.install：
#   固件 ai_action.c 的 act_from_mcp() 把 MCP 工具名规整成"去 self.、点换下划线"，
#   网关这边要按规整后的短名下发，否则设备侧查表查不到。
MINIAPP_DIR = Path(CONFIG["static_dir"]) / "miniapps"
MINIAPP_DIR.mkdir(parents=True, exist_ok=True)
MINIAPP_MAX_BYTES = 64 * 1024            # 与固件 MINIAPP_MAX_SOURCE_BYTES 对齐
MINIAPP_ID_RE = re.compile(r"^[a-z0-9][a-z0-9_-]{0,63}$")
MINIAPP_VER_RE = re.compile(r"^[0-9A-Za-z][0-9A-Za-z._-]{0,15}$")


def _miniapp_base(request: Request) -> str:
    """设备能访问到的绝对前缀：优先 config.public_base，其次退回请求头。"""
    base = str(CONFIG.get("public_base") or "").strip()
    if base:
        return base.rstrip("/")
    host = request.headers.get("host") or f"127.0.0.1:{CONFIG['port']}"
    return f"http://{host}"


def _miniapp_publish(payload: dict, base: str) -> dict:
    """校验 + 落盘。返回设备 install 需要的四个字段（url/size/hash/version）。"""
    app_id = str(payload.get("id") or "").strip()
    version = str(payload.get("version") or "").strip() or "v1"
    code = payload.get("code")
    if not isinstance(code, str) or not code.strip():
        raise HTTPException(status_code=400, detail="code 必填（Lua 源码）")
    if not MINIAPP_ID_RE.match(app_id):
        raise HTTPException(status_code=400,
                            detail="id 只允许小写字母/数字/下划线/连字符，1-64 位")
    if not MINIAPP_VER_RE.match(version):
        raise HTTPException(status_code=400,
                            detail="version 只允许字母/数字/./_/-，1-16 位")

    raw = code.encode("utf-8")
    if len(raw) > MINIAPP_MAX_BYTES:
        raise HTTPException(status_code=413,
                            detail=f"code 过大 {len(raw)} B（上限 {MINIAPP_MAX_BYTES} B）")

    safe = f"{app_id}-{version}.lua"          # 两个值都过正则 ⇒ 不可能穿越
    path = MINIAPP_DIR / safe
    path.write_bytes(raw)
    digest = hashlib.md5(raw).hexdigest()
    url = f"{base}/static/miniapps/{safe}"
    log.info("miniapp publish %s (%d B md5=%s)", safe, len(raw), digest)
    return {"ok": True, "id": app_id, "version": version, "file": safe,
            "size": len(raw), "hash": digest, "url": url}


@app.post("/miniapp/publish")
async def miniapp_publish(payload: dict, request: Request):
    """只落盘、不安装：{"id","version","code"} → {"url","size","hash"}。

    插件先 publish 拿到 URL，再自己决定什么时候 deploy（或塞进二维码），
    也可以纯当静态托管用。
    """
    return _miniapp_publish(payload, _miniapp_base(request))


@app.post("/miniapp/deploy")
async def miniapp_deploy(payload: dict, request: Request):
    """落盘 + 下发到设备：{"session_id","id","version","name","code"}。

    name 是屏上标题，固件按 24 字节截断（中文 UTF-8 下约 8 个字）。
    设备回执会带回 runtime_not_enabled / bad_hash 这类原因，插件原样转述。
    """
    sid = str(payload.get("session_id") or "").strip()
    if not sid:
        raise HTTPException(status_code=400, detail="session_id 必填")
    pub = _miniapp_publish(payload, _miniapp_base(request))
    name = str(payload.get("name") or pub["id"]).strip()[:24]
    conn = SESSIONS.get(sid)
    if not conn:
        return {"ok": False, "reason": "device_offline", "published": pub}
    res = await run_action(
        sid, conn["ws"], "miniapp_install",
        {"id": pub["id"], "version": pub["version"], "name": name,
         "url": pub["url"], "size": pub["size"], "hash": pub["hash"]},
        timeout=float(payload.get("timeout", 60)))
    return {"ok": bool(res.get("ok")), "published": pub,
            "data": res.get("data", ""), "timeout": bool(res.get("timeout"))}


# ---------------------------------------------------------------- App 包（ESP-Claw 官方格式）
# 与固件 miniapp_store.c / 官方 app-package-spec.md 对齐：
#   落盘：static/apps/<id>/{launcher.json, scripts/, assets/}
#   清单：static/apps/<id>/_metadata.json（files[] + file_meta{size,md5} + total_size）
#   设备：拉 _metadata.json → 逐文件下载到 staging → 校验 launcher.json → 原子切换
#
# ★ 与旧 /miniapp/* 的关系：旧接口保留（单文件 <id>-<ver>.lua + miniapp_install），
#   新接口 apps/* 是目录包，设备用 apps_install 动作；两者并存，互不影响。
APPS_DIR = Path(CONFIG["static_dir"]) / "apps"
APPS_HISTORY = APPS_DIR / ".history"
APPS_TMP = APPS_DIR / ".tmp"
for _d in (APPS_DIR, APPS_HISTORY, APPS_TMP):
    _d.mkdir(parents=True, exist_ok=True)

APP_ID_RE = re.compile(r"^[a-z0-9][a-z0-9_-]{0,63}$")   # 云端强制小写（设备端放宽到官方大小写规则）
APP_REL_RE = re.compile(r"^[A-Za-z0-9_.-]+(/[A-Za-z0-9_.-]+){0,3}$")
APP_MAX_FILES = 16
APP_MAX_FILE_BYTES = 64 * 1024
APP_MAX_PKG_BYTES = 96 * 1024
APP_MANIFEST_MAX = 4096
APP_REQUIRES = ["screen", "touch", "input", "sound"]
# 本机（pet_companion 固件）真正注册进 Lua 的模块；其余一律算"生态侧能力"，设备端会在装机时拒绝
APP_SUPPORTED_MODULES = {"screen", "input", "touch", "sound", "app",
                         "table", "string", "math", "utf8", "_G"}
REQ_RE = re.compile(r"""(?<![\w.])require\s*\(\s*['"]([^'"\s]+)['"]""")


def _scan_requires(files: dict) -> list:
    """扫包内 .lua 里的直接 require("x")，用于把 requires 声明写准。

    注意：这里不排除 pcall(require, ...)，软依赖也如实声明——它只是提示，
    不阻断发布；设备侧预检会区分硬依赖和软依赖。
    """
    found: list = []
    for rel, raw in files.items():
        if not rel.endswith(".lua"):
            continue
        text = raw.decode("utf-8", "replace")
        for m in REQ_RE.finditer(text):
            name = m.group(1)
            if name not in found:
                found.append(name)
    return found



def _app_rel_ok(rel: str) -> bool:
    return bool(rel) and len(rel) <= 95 and bool(APP_REL_RE.match(rel)) and ".." not in rel


def _app_collect_files(payload: dict) -> dict:
    """把请求里的 files 归一成 {相对路径: bytes}；允许只给 code（自动包成单脚本）。"""
    items = payload.get("files")
    if not isinstance(items, list) or not items:
        code = payload.get("code")
        if isinstance(code, str) and code.strip():
            items = [{"path": "scripts/main.lua", "text": code}]
    if not isinstance(items, list) or not items:
        raise HTTPException(status_code=400, detail="files 必填（或给 code 单脚本）")

    out: dict = {}
    for it in items:
        if not isinstance(it, dict):
            raise HTTPException(status_code=400, detail="files[] 必须是对象")
        rel = str(it.get("path") or "").strip()
        if not _app_rel_ok(rel):
            raise HTTPException(status_code=400, detail=f"非法包内路径: {rel!r}")
        if "base64" in it:
            try:
                raw = base64.b64decode(str(it["base64"]), validate=True)
            except Exception:
                raise HTTPException(status_code=400, detail=f"{rel}: base64 解码失败")
        else:
            text = it.get("text", it.get("content"))
            if not isinstance(text, str):
                raise HTTPException(status_code=400, detail=f"{rel}: 需要 text 或 base64")
            raw = text.encode("utf-8")
        if not raw:
            raise HTTPException(status_code=400, detail=f"{rel}: 空文件")
        if len(raw) > APP_MAX_FILE_BYTES:
            raise HTTPException(status_code=413,
                                detail=f"{rel}: {len(raw)} B 超过单文件上限 {APP_MAX_FILE_BYTES} B")
        if rel in out:
            raise HTTPException(status_code=400, detail=f"{rel}: 重复文件")
        out[rel] = raw
    if len(out) > APP_MAX_FILES:
        raise HTTPException(status_code=413, detail=f"文件数 {len(out)} 超过上限 {APP_MAX_FILES}")
    return out


def _app_manifest(payload: dict, app_id: str, files: dict) -> dict:
    """生成/补齐 launcher.json（官方 schema_version=1 + 我们的扩展字段）。"""
    raw = files.get("launcher.json")
    if raw is not None:
        try:
            man = json.loads(raw.decode("utf-8"))
        except Exception:
            raise HTTPException(status_code=400, detail="launcher.json 不是合法 JSON")
        if not isinstance(man, dict):
            raise HTTPException(status_code=400, detail="launcher.json 必须是对象")
        if man.get("schema_version") != 1:
            raise HTTPException(status_code=400, detail="launcher.json.schema_version 必须为 1")
        if man.get("id") != app_id:
            raise HTTPException(status_code=400, detail="launcher.json.id 必须等于包 id")
    else:
        man = {"schema_version": 1, "id": app_id}

    entry = str(man.get("entry") or "").strip()
    if not entry:
        entry = "scripts/main.lua"
    if entry not in files or not entry.endswith(".lua"):
        raise HTTPException(status_code=400,
                            detail=f"entry 必须在 files 内且以 .lua 结尾: {entry}")
    man["entry"] = entry

    dname = str(man.get("display_name") or "").strip() or str(payload.get("name") or "").strip()
    man["display_name"] = dname or app_id
    man["version"] = str(man.get("version") or payload.get("version") or "v1").strip() or "v1"

    if not isinstance(man.get("args"), dict):
        man["args"] = {}
    order = man.get("order")
    if not isinstance(order, int):
        try:
            man["order"] = int(payload.get("order") or 10)
        except Exception:
            man["order"] = 10
    man["visible"] = bool(man.get("visible", True))

    icon = man.get("icon")
    if icon and icon not in files:
        log.warning("%s: icon %s 不在包内，按官方规则回退默认图标", app_id, icon)
        man.pop("icon", None)
    if not man.get("icon") and "assets/icon.jpg" in files:
        man["icon"] = "assets/icon.jpg"

    man["builtin"] = bool(man.get("builtin", False))
    man["runtime"] = str(man.get("runtime") or "claw-screen")

    # requires：模型声明的 + 脚本里实际 require 的，合并后写准（生态互通的判据）
    reqs = man.get("requires")
    if not isinstance(reqs, list) or not reqs:
        reqs = list(APP_REQUIRES)
    reqs = [str(r) for r in reqs if isinstance(r, str)]
    for name in _scan_requires(files):
        if name not in reqs:
            reqs.append(name)
    man["requires"] = reqs
    unsupported = [r for r in reqs if r not in APP_SUPPORTED_MODULES]
    if unsupported:
        log.warning("%s: requires %s 本机没有，设备侧会以 unsupported_module 拒绝安装",
                    app_id, unsupported)

    if not isinstance(man.get("catalog"), dict):
        desc = str(payload.get("description") or "").strip() or f"{man['display_name']}：Lua 小应用"
        tags = payload.get("tags")
        man["catalog"] = {
            "description": desc[:200],
            "description_i18n": {"zh-cn": desc[:200]},
            "author": str(payload.get("author") or "pet_companion"),
            "category": payload.get("category") or ["utility"],
            "tags": tags if isinstance(tags, list) else [],
            "peripherals": ["display", "speaker", "button"],
        }
    return man


def _app_publish(payload: dict, base: str) -> dict:
    """校验 + 落盘成官方目录包，返回设备需要的 package_url / total_size / entry。"""
    app_id = str(payload.get("id") or "").strip()
    version = str(payload.get("version") or "").strip() or "v1"
    if not APP_ID_RE.match(app_id):
        raise HTTPException(status_code=400,
                            detail="id 只允许小写字母/数字/下划线/连字符，1-64 位")
    if not MINIAPP_VER_RE.match(version):
        raise HTTPException(status_code=400, detail="version 不合法（1-16 位字母数字._-）")

    files = _app_collect_files(payload)
    man = _app_manifest(payload, app_id, files)
    man_raw = json.dumps(man, ensure_ascii=False, indent=2).encode("utf-8")
    if len(man_raw) > APP_MANIFEST_MAX:
        raise HTTPException(status_code=413,
                            detail=f"launcher.json {len(man_raw)} B 超过 {APP_MANIFEST_MAX} B")
    files["launcher.json"] = man_raw

    total = sum(len(v) for v in files.values())
    if total > APP_MAX_PKG_BYTES:
        raise HTTPException(status_code=413,
                            detail=f"整包 {total} B 超过上限 {APP_MAX_PKG_BYTES} B")

    entry = man["entry"]
    order = ["launcher.json"] + sorted(p for p in files if p != "launcher.json")
    meta = {
        "kind": "app",
        "name": app_id,
        "version": version,
        "schema_version": 1,
        "total_size": total,
        "entry": entry,
        "requires": man.get("requires") or [],
        "runtime": man.get("runtime") or "claw-screen",
        "files": order,
        "file_meta": {p: {"size": len(files[p]), "md5": hashlib.md5(files[p]).hexdigest()}
                      for p in files},
    }

    tmp = APPS_TMP / uuid.uuid4().hex
    tmp.mkdir(parents=True, exist_ok=True)
    try:
        # 官方发布顺序：先写支撑文件，最后写 launcher.json
        for rel in order:
            if rel in ("launcher.json", "_metadata.json"):
                continue
            dst = tmp / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_bytes(files[rel])
        (tmp / "launcher.json").write_bytes(man_raw)
        (tmp / "_metadata.json").write_text(
            json.dumps(meta, ensure_ascii=False, indent=2), encoding="utf-8")

        target = APPS_DIR / app_id
        if target.exists():
            hist = APPS_HISTORY / app_id
            hist.mkdir(parents=True, exist_ok=True)
            old_ver = "unknown"
            try:
                old_meta = json.loads((target / "_metadata.json").read_text(encoding="utf-8"))
                old_ver = str(old_meta.get("version") or "unknown")
            except Exception:
                pass
            dst_hist = hist / old_ver
            if dst_hist.exists():
                shutil.rmtree(dst_hist)
            shutil.copytree(target, dst_hist)
            shutil.rmtree(target)
        shutil.move(str(tmp), str(target))
    except Exception:
        shutil.rmtree(tmp, ignore_errors=True)
        raise

    log.info("app publish %s %s (%d B %d files)", app_id, version, total, len(files))
    return {
        "ok": True,
        "id": app_id,
        "version": version,
        "total_size": total,
        "files": len(files),
        "entry": entry,
        "display_name": man["display_name"],
        "package_url": f"{base}/static/apps/{app_id}",
        "manifest_url": f"{base}/static/apps/{app_id}/_metadata.json",
    }


@app.post("/apps/publish")
async def apps_publish(payload: dict, request: Request):
    """只落盘不安装：{"id","version","name","files":[{path,text|base64}],"description"}"""
    return _app_publish(payload, _miniapp_base(request))


@app.post("/apps/deploy")
async def apps_deploy(payload: dict, request: Request):
    """落盘 + 下发 v2 App 包安装动作（设备按官方包格式逐文件安装并自启动）。

    注意：设备 MCP 工具名 `self.miniapp.apps_install` 在对上层暴露时按
    `self.` 后面的路径拼成 `miniapp_apps_install`（见 ai_action.c）；
    2026-12-17 前这里误写成 `apps_install`，设备不认识该动作，表现为
    "超时 60s（设备没回话）"，实际包已落盘但从未下发安装。
    """
    sid = str(payload.get("session_id") or "").strip()
    if not sid:
        raise HTTPException(status_code=400, detail="session_id 必填")
    pub = _app_publish(payload, _miniapp_base(request))
    conn = SESSIONS.get(sid)
    if not conn:
        return {"ok": False, "reason": "device_offline", "published": pub}
    tools = {t.get("name") for t in (conn.get("caps") or {}).get("tools", [])}
    if tools and "miniapp_apps_install" not in tools:
        return {"ok": False, "reason": "device_no_app_package", "published": pub}
    res = await run_action(
        sid, conn["ws"], "miniapp_apps_install",
        {"id": pub["id"], "version": pub["version"], "name": pub["display_name"][:32],
         "base_url": pub["package_url"], "size": pub["total_size"]},
        timeout=float(payload.get("timeout", 75)))
    return {"ok": bool(res.get("ok")), "published": pub,
            "data": res.get("data", ""), "timeout": bool(res.get("timeout"))}


@app.post("/apps/remove")
async def apps_remove(payload: dict):
    """删掉一个已发布包（历史保留在 static/apps/.history/<id>/）。"""
    app_id = str(payload.get("id") or "").strip()
    if not APP_ID_RE.match(app_id):
        raise HTTPException(status_code=400, detail="bad id")
    target = APPS_DIR / app_id
    if not target.exists():
        return {"ok": False, "reason": "not_found"}
    shutil.rmtree(target)
    return {"ok": True, "id": app_id}


@app.get("/apps/list")
async def apps_list():
    """已发布包清单（运维/自检用）。"""
    items = []
    for d in sorted(APPS_DIR.iterdir()):
        if d.name.startswith(".") or not d.is_dir():
            continue
        try:
            meta = json.loads((d / "_metadata.json").read_text(encoding="utf-8"))
        except Exception:
            meta = {}
        items.append({
            "id": d.name,
            "version": meta.get("version", ""),
            "total_size": meta.get("total_size", 0),
            "files": meta.get("files", []),
            "entry": meta.get("entry", ""),
            "requires": meta.get("requires", []),
            "runtime": meta.get("runtime", ""),
            "url": f"/static/apps/{d.name}",
        })
    return {"ok": True, "n": len(items), "apps": items}


@app.get("/health")
async def health():
    return {
        "ok": True,
        "uptime_s": round(time.time() - START_TS, 1),
        "sessions": {sid: round(time.time() - v["connected_at"], 1) for sid, v in SESSIONS.items()},
        "caps": {sid: [t.get("name") for t in (v.get("caps") or {}).get("tools", [])]
                 for sid, v in SESSIONS.items()},
        "tts": bool(PROVIDERS["tts"]),
        "stt": bool(PROVIDERS["stt"]),
        "pending_actions": len(PENDING_ACTIONS),
        "version": "0.8.1",
        # ★ 2026-12-01：官方 App 包（/apps/*）已上线。部署后 curl /health 看到
        #   apps_v2=true 才能确认跑的是新版（旧版没有该键）。
        "apps_v2": True,
        "apps_v2_action": "miniapp_apps_install",
        # ★ §40：文字随 audio 帧下发（设备起播才显示）。部署后 curl /health
        #   看到这个字段为 true，才能确认跑的是新版脚本（旧版没有该键）。
        "tts_text_align": True,
    }


if __name__ == "__main__":
    import uvicorn

    uvicorn.run(app, host="0.0.0.0", port=CONFIG["port"], log_level="info")
