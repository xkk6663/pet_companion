# -*- coding: utf-8 -*-
"""桌宠设备工具（astrbot_plugin_pet_device）

把 ESP32 桌宠的物理能力注册成 LLM 的 function tool，让大肥鱼"知道自己有手"。

★ 本版核心变化：**工具清单不再写在本文件里**。
    设备连上网关后会把 `{"type":"caps"}` 能力表上报（固件 ai_action.c 的
    `TOOLS[]` 就是唯一真相），本插件拉下来动态注册成 `pet_<name>`。
    因此**加一个设备动作只需要改固件**——云端（网关 + 本插件）一行都不用动。
    文件里的 `_DEFAULT_TOOLS` 只是兜底：设备没升级 / 首次启动还没连上时用它。

链路（全部是真实执行，不是嘴上说说）：

    LLM 决定调用 ──> 本插件 POST 网关 /action ──> 网关 WS 下发 {"type":"action"}
                                                     │
                            设备 ai_action.c 执行 ──┘
                                                     │
    本插件拿到真实结论 <── 网关等 action_result <──────┘
    └─> 交回 LLM 组织自然语言

为什么不直接做 MCP：
    网关的 `/action` 就是 relay 入口，设备端也只认动作名。再套一层 JSON-RPC
    只是换个信封，不增加任何能力；而 AstrBot 的 HTTP 接口本身不接受 tools 参数，
    工具表最终必须落进插件——所以"设备自述 + 插件动态注册"是这里的最短路径。

★ 会话识别：网关给设备的 session_id 是 `xz-s31-<MAC后两字节>`，
  AstrBot 的 unified_msg_origin 形如
  `webchat:FriendMessage:webchat!xiao1!xz-s31-fc50`，取最后一个 `!` 之后就是它。
  面板网页会话是 uuid，因此不会误判。
"""

import asyncio
import json
import urllib.request

from astrbot.api import logger
from astrbot.api import llm_tool
from astrbot.api.star import Context, Star
from astrbot.api.event import AstrMessageEvent

# 宿主机上的 pet-gateway（systemd）。容器内走 docker bridge 网关地址，
# 与 workkit 访问面板用的是同一个 172.18.0.1。
GATEWAY = "http://172.18.0.1:8081"
DEVICE_SID_PREFIX = "xz-s31-"
TOOL_PREFIX = "pet_"

# 能力表同步间隔（秒）。设备换固件重启后最多这么久自动对齐；
# 没有变化时只有一次 8 秒超时的 GET，代价可忽略。
SYNC_EVERY = 45.0

# 兜底能力表：设备没上报 caps 时用（字段与固件上报完全一致）
_DEFAULT_TOOLS = [
    {
        "name": "punch",
        "label": "打卡",
        "desc": ("在桌宠设备上打卡签到。设备会开摄像头做人脸识别，成功后记一条"
                 "考勤并把打卡照片存进 SD 卡。失败时照实说明原因，不要编造已经打上。"),
        "params": [],
        "timeout_ms": 45000,
    },
    {
        "name": "capture",
        "label": "拍照",
        "desc": "让桌宠设备拍一张照片，存进设备自己的 SD 卡，不上传云端。",
        "params": [],
        "timeout_ms": 20000,
    },
    {
        "name": "music",
        "label": "点歌",
        "desc": ("让桌宠设备播放一首歌，从设备喇叭出声。起播成功后别再长篇说话，"
                 "会盖住音乐。"),
        "params": [{"name": "name", "type": "string",
                    "description": "用户原话里的歌名，原样使用，不要改写或翻译"}],
        "timeout_ms": 12000,
    },
    {
        "name": "wallpaper",
        "label": "换壁纸",
        "desc": "给桌宠换一张壁纸，从设备本地壁纸池里随机选一张，不联网下载。",
        "params": [],
        "timeout_ms": 8000,
    },
    {
        "name": "volume",
        "label": "音量",
        "desc": ("设置桌宠设备的扬声器音量（0-90，0 静音）。用户说大声点/小声点/"
                 "调音量/静音，或给出具体数值时调用。"),
        "params": [{"name": "value", "type": "integer",
                    "description": "目标音量 0-90；0 是静音"}],
        "timeout_ms": 4000,
    },
]

_OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))


def _req_json(method, path, payload=None, timeout=15):
    """打网关并解析 JSON。网络/解析异常向上抛，由调用方兜。"""
    url = GATEWAY + path
    body = None if payload is None else json.dumps(payload, ensure_ascii=False).encode()
    req = urllib.request.Request(
        url, data=body, method=method,
        headers={"Content-Type": "application/json"} if body else {},
    )
    with _OPENER.open(req, timeout=timeout) as r:
        return json.loads(r.read().decode("utf-8", "replace"))


class PetDevice(Star):
    def __init__(self, context: Context, config: dict = None):
        super().__init__(context)
        self._caps_sig = ""
        self._registered = set()
        self._sync_task = None
        # 先注册兜底表：即便设备还没连上，工具也已经在 LLM 的 tools 里，
        # 不会出现"刚重启完 AstrBot，大肥鱼突然又说自己没手"的窗口。
        self._register(_DEFAULT_TOOLS)
        try:
            self._sync_task = asyncio.get_running_loop().create_task(self._sync_loop())
            logger.info("[pet_device] 能力表同步任务已启动（每 %.0fs）", SYNC_EVERY)
        except RuntimeError:
            logger.warning("[pet_device] 无运行中的事件循环，能力表同步未启动（用兜底表）")

    # ---------------- 能力表同步 ----------------

    async def _sync_loop(self):
        await asyncio.sleep(2)          # 让 AstrBot 先把工具集初始化完
        while True:
            try:
                await self._sync_once()
            except Exception as e:      # noqa: BLE001
                logger.debug(f"[pet_device] 能力表同步失败（设备可能离线）: {e}")
            await asyncio.sleep(SYNC_EVERY)

    async def _sync_once(self):
        caps = await asyncio.to_thread(_req_json, "GET", "/caps", None, 8)
        tools = caps.get("tools") or []
        if not tools:
            # 设备离线：**保留现有注册**，不下线工具。
            # 否则设备一断线，"打个卡"就退化成 LLM 空口答应（历史上就是这么翻车的）。
            return
        sig = json.dumps(
            [{k: t.get(k) for k in ("name", "desc", "params", "timeout_ms")} for t in tools],
            sort_keys=True, ensure_ascii=False,
        )
        if sig == self._caps_sig:
            return
        self._register(tools)
        self._caps_sig = sig
        logger.info("[pet_device] 能力表已同步：%s",
                    [t.get("name") for t in tools if t.get("name")])

    def _register(self, tools):
        """把能力表注册成 pet_<name> 工具（重复调用幂等）。"""
        try:
            mgr = self.context.provider_manager.llm_tools
        except Exception as e:          # noqa: BLE001
            logger.error(f"[pet_device] 拿不到 func_tool_manager: {e}")
            return

        new_names = set()
        for t in tools:
            name = (t.get("name") or "").strip()
            if not name or name == "status":    # status 是本插件内置的，别覆盖
                continue
            params = t.get("params")
            if not isinstance(params, list):
                params = []
            desc = (t.get("desc") or "").strip() or f"操作桌宠设备：{name}"
            wait = float(t.get("timeout_ms") or 20000) / 1000.0
            full = TOOL_PREFIX + name
            try:
                mgr.add_func(full, params, desc, self._make_handler(name, wait))
                new_names.add(full)
            except Exception as e:      # noqa: BLE001
                logger.error(f"[pet_device] 注册 {name} 失败: {e}")

        # ★ 能力表缩水 / 改名时，把不再存在的工具摘掉。
        #   否则旧动作会永远留在 LLM 的 tools 里：模型照样去调，
        #   网关只能回"设备没这动作"，白白浪费一轮对话。
        for old in sorted(self._registered - new_names):
            try:
                mgr.remove_func(old)
                logger.info(f"[pet_device] 工具下线：{old}")
            except Exception as e:      # noqa: BLE001
                logger.error(f"[pet_device] 移除 {old} 失败: {e}")
        self._registered = new_names

    def _make_handler(self, action: str, wait: float):
        async def _handler(event: AstrMessageEvent, **kwargs):
            return await self._run(event, action, kwargs, wait)
        return _handler

    # ---------------- 内部 ----------------

    def _device_sid(self, event) -> str:
        """从会话标识里取设备 session_id；不是设备会话返回空串。"""
        try:
            umo = str(getattr(event, "unified_msg_origin", "") or "")
        except Exception:
            return ""
        sid = umo.rsplit("!", 1)[-1].strip()
        return sid if sid.startswith(DEVICE_SID_PREFIX) else ""

    async def _run(self, event, name: str, args: dict = None, wait: float = 20.0) -> str:
        """统一入口：校验会话 → 转发 → 把结论整理成给模型看的一句话。"""
        sid = self._device_sid(event)
        if not sid:
            # 面板网页 / 其它渠道：不拦，只说明没设备可操作，别让模型硬演。
            return json.dumps({
                "ok": False,
                "reason": "当前会话不是桌宠设备（没有可操作的物理设备）",
            }, ensure_ascii=False)

        payload = {
            "session_id": sid,
            "name": name,
            "args": args or {},
            "timeout": wait,
        }
        try:
            res = await asyncio.to_thread(
                _req_json, "POST", "/action", payload, wait + 12)
        except Exception as e:          # noqa: BLE001
            logger.error(f"[pet_device] {name} 调用网关失败: {e}")
            return json.dumps({
                "ok": False,
                "reason": f"网关不可达（{e}），设备没被操作",
            }, ensure_ascii=False)

        if res.get("reason") == "device_offline":
            return json.dumps({
                "ok": False,
                "device": sid,
                "reason": "桌宠设备当前没连上网关（可能没上电或 Wi-Fi 断了）",
            }, ensure_ascii=False)

        ok = bool(res.get("ok"))
        out = {"ok": ok, "device": sid, "data": res.get("data", "")}
        if res.get("timeout"):
            out["reason"] = "设备收到了指令但没在时限内回话"
        elif not ok:
            out["reason"] = res.get("data") or "设备执行失败（没给原因）"
        logger.info(f"[pet_device] {name} -> ok={ok} data={(out.get('data') or '')[:60]}")
        return json.dumps(out, ensure_ascii=False)

    # ---------------- 内置工具 ----------------

    @llm_tool(name="pet_status")
    async def pet_status(self, event: AstrMessageEvent) -> str:
        """查询桌宠设备是否在线、挂了几台、自报有哪些能力。

        只在用户问“设备在不在”“连上了吗”“桌宠醒着吗”这类**状态问题**时调用；
        不要用它代替真正的动作（要打卡就调 pet_punch，别先查状态）。

        Returns:
            JSON：online 表示当前是否有设备连着网关，tools 是设备自报的能力名。
        """
        try:
            d = await asyncio.to_thread(_req_json, "GET", "/health", None, 8)
        except Exception as e:          # noqa: BLE001
            logger.error(f"[pet_device] status 查询失败: {e}")
            return json.dumps({"ok": False, "reason": f"网关不可达（{e}）"},
                              ensure_ascii=False)
        sessions = d.get("sessions") or {}
        return json.dumps({
            "ok": True,
            "online": bool(sessions),
            "count": len(sessions),
            "sessions": list(sessions.keys()),
            "tools": d.get("caps") or {},
        }, ensure_ascii=False)
