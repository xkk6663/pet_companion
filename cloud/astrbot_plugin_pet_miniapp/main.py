# -*- coding: utf-8 -*-
"""一句话生成小应用（astrbot_plugin_pet_miniapp）

链路：

    用户："给桌宠做个番茄钟"
        │
    LLM ──pet_miniapp_build──> 本插件（校验、拼 payload）
        │
        └─> POST 网关 /miniapp/deploy {session_id,id,version,name,code}
                │  ① 落盘 static/miniapps/<id>-<ver>.lua，算 MD5
                │  ② 下发 action miniapp_install {url,size,hash,...}
                ▼
            设备 ai_miniapp.c 下载 → 验长度+MD5 → 候选 VM 跑 on_start/on_tick
                │
            设备回执 ──> 网关 ──> 本插件 ──> 一句话交回模型

设计边界：
  · 插件**不**直接连设备（设备在 NAT 后），只打网关；
  · 生成质量的关键不在代码模板，而在 TOOL_DESC 里的 Lua 接口速查表 ——
    模型看不到固件，只能照这张表写；
  · 设备回 runtime_not_enabled / bad_hash 时必须原样转述，不许被模型圆成"装好了"。
"""

from __future__ import annotations

import asyncio
import json
import re
import urllib.error
import urllib.request

from astrbot.api import logger
from astrbot.api.event import AstrMessageEvent, filter
from astrbot.api.star import Context, Star

TOOL_NAME = "pet_miniapp_build"
DEVICE_SID_PREFIX = "xz-s31-"

# ------------------------------------------------------------------ Lua 速查表
# ★ 这张表是生成成功率的命门：模型必须知道每个 API 的真实签名与上限。
#   等 M1/M2 的绑定落地后，凡与固件不一致的签名以固件为准，同步改这里。
# 2026-11-29（F59）：这张表必须与固件现状严格一致，否则模型写出的代码一跑就报错。
# 固件当前真实开放的只有 screen.* 和 input.*（无 json / storage / clock / http / led）。
LUA_SDK = """\
【设备事实】800x480 触摸屏；四键 SET/MODE/VOL-/VOL+；有扬声器音效。无摄像头、无网络、无文件。
【产品键位约定·必须遵守】SET=暂停/继续；MODE=退出（调 app.exit()）；VOL-/VOL+=系统音量，
                   应用不要拿来当游戏方向键，也别拦截。
【交互】触摸优先。滑动累计位移 >=30~40px 就立即响应，不要等抬手；点屏绝不做暂停（会误触）。

可用 API（只有这些，不存在的就是没有；别写 io/os/json/clock/http/led/require）：
screen.begin()                        开一帧（800x480，原点左上，默认黑底）
screen.rect(x,y,w,h,color)            实心矩形；color=0xRRGGBB
screen.circle(cx,cy,r,color)          实心圆
screen.line(x1,y1,x2,y2,color,w)      线；线宽 1-4
screen.arc(cx,cy,r,a0,a1,color,w)     圆弧；角度 0-360 顺时针
screen.text(x,y,"文本",size,color)    size<20→14px 英文；20~39→20px；>=40→48px；
                                     含中文一律 28px。单条 <=127 字节，返回写入字节数。
screen.present()                      提交本帧（必须调用，否则不刷新）；返回 true/false

input.pop() -> key, evt               取一个按键；没有返回 nil
                                     key: 0=SET 1=MODE 2=VOL- 3=VOL+
                                     evt: 0=按下 1=抬起 2=单击 3=双击 4=长按结束
input.count() -> n                   队列剩余数
touch.pop() -> x, y, evt              取一个触点；x/y 为 0-799/0-479；evt:0=按下 1=移动 2=抬起
touch.down() -> bool                  当前是否有手指
touch.count() -> n                    队列剩余数
sound.beep(freq, ms)                  音效；freq 60-4000，ms 30-120；两次至少隔 50ms，别每帧响
app.exit()                            退出应用到主界面（MODE 键里调）

生命周期：必须定义**全局** on_tick(dt)（dt≈20ms）；可选**全局** on_start()；
         按键回调二选一（新代码用 on_button）：
           on_button(k, e)          k:0=SET 1=MODE 2=VOL- 3=VOL+；e:0按下1抬起2单击3双击4长按结束
           on_button_click(name)    老写法仍兼容，name="set"/"mode"/"vol_down"/"vol_up"
         可选 on_touch(x,y,e)。与 pop 轮询二选一，别混用。
         ★ 不要写 local function on_tick / local function on_start —— local 不可见，等于没定义。

包格式：设备按 ESP-Claw 官方 App 包（launcher.json + scripts/ + assets/）安装。
        云端会自动生成 launcher.json（entry=scripts/main.lua、display_name、catalog），
        **你只写这一段 Lua 源码**，不要自己写 launcher.json / _metadata.json，也不要写 require 多文件。
        ★ require 在设备上是关闭的：写了 require("lvgl") 这类，设备会在**安装阶段**直接拒绝
          （回执 unsupported_module:lvgl）。需要图形能力就用上面的 screen.*，不要引入任何模块。

硬限制：图元 <=128/帧；文本 <=40 条/帧；单条文本 <=127B；Lua 堆 256KB；
       单次 on_tick 控制在 15ms 内，禁止死循环/sleep；源码建议 <=8KB（硬上限 64KB）。
渲染：每帧 begin()…present() 配对；每帧重画整屏背景会让整屏变脏（约 25-38fps 上限），
     能只画变化元素就只画变化元素。
"""
# 注：audio/tts、网络、存储属二期，未开放；不要写。

TOOL_DESC = f"""\
在桌宠设备上现场生成并安装一个 Lua 小应用（能画界面、读按键和触摸、放音效）。
用户说"做个番茄钟 / 计个时 / 显示个日历 / 记个数 / 写个小游戏"这类**要设备自己跑起来**的需求时调用；
只是聊天、或想让设备做已有动作（打卡/拍照/点歌/调音量/换壁纸）时不要用它。

硬件事实（不要虚构）：800x480 彩色触摸屏；按键 SET/MODE/VOL-/VOL+；有扬声器和 RGB 灯（灯未开放）、
无摄像头权限。应用运行在全屏画布上，退出由 MODE 键触发 app.exit()（宿主另有长按 SET 3 秒兜底）。

生成规则（全部是硬要求）：
1) 必须定义 on_tick(dt)，dt≈20ms；里面不许阻塞、sleep、死循环，单次 <15ms；
2) 每帧 screen.begin() … screen.present()；不画就不刷新；
   ★ 设备用"首个 on_tick 是否 present"判断装机成功：刷新累加器要给大初值（acc=1000），
     第一个 tick 立刻画一帧，否则回 no_frame、装了也打不开；
3) 禁止 io / os / package / debug / coroutine / require；
4) 只用速查表里的 API，签名逐字一致；
5) 键位：SET=暂停/继续（e==0 就响应，别等单击），MODE=app.exit() 退出，
   VOL-/VOL+ 是系统音量、不参与玩法；
6) 触摸优先：滑动 >=30~40px 立即响应（别等抬手），点屏不做暂停；
7) 画面里不写操作说明文字（说明归 APPS 页/语音）；只留必要 HUD（分数/生命/PAUSED/GAME OVER）；
8) 代码精简：建议 <=8KB；图元 <=128/帧、文本 <=40 条/帧、单条 <=127B；
9) 中文直接写 UTF-8 字符串；整个源码不要 Markdown 围栏、不要 BOM；
10) 音效稀疏：吃到/合并/击中 45~70ms 高音，失败 300~450ms 低音，两次至少隔 50ms；
11) 布局留在 800x480 内，四周至少 8px 安全边；
12) 装好后设备会自己切到这个应用；用户回主界面后可在 APPS 列表里再启动/删除。

API 速查表：
{LUA_SDK}
"""

TOOL_ARGS = [
    {"type": "string", "name": "name",
     "description": "应用显示名，中文 2-8 个字，会显示在屏幕和 APPS 列表上"},
    {"type": "string", "name": "code",
     "description": "完整 Lua 源码（含 on_start/on_tick），直接可执行，不要 Markdown 代码块；"
                    "不要写 launcher.json（云端自动生成）"},
    {"type": "string", "name": "id",
     "description": "应用标识，小写字母/数字/-/_，1-64 位；不填则按名字自动生成"},
    {"type": "string", "name": "version",
     "description": "版本号，字母数字/./_/-，≤16 位；不填用 v1"},
    {"type": "string", "name": "description",
     "description": "一句话说明这个应用做什么（会写进 launcher.json 的 catalog，用于生态商店和列表页），≤60 字"},
]

_OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))
_ID_OK = re.compile(r"^[a-z0-9][a-z0-9_-]{0,63}$")
_VER_OK = re.compile(r"^[0-9A-Za-z][0-9A-Za-z._-]{0,15}$")
_CN_RE = re.compile(r"[^\x00-\x7f]")

TRIGGER_WORDS = ("小应用", "应用", "小程序", "做个", "生成", "写个", "界面", "游戏", "计时", "番茄钟")

# 设备回执 → 给模型看的人话（关键：不许把它圆成"装好了"）
REASON_MAP = {
    "runtime_not_enabled": "设备已收到并校验了源码，但固件里的 Lua 运行时还没启用（M1 未落地），"
                           "现在**没有**真正跑起来。请如实告诉用户：代码写好了、设备也收到了，"
                           "差固件侧运行时，等烧了 M1 的固件再试。",
    "bad_hash": "设备下载到的源码 MD5 与下发值不一致（多半是下载被截断），旧应用保持不变。",
    "bad_size": "设备拉到的源码长度不对，安装中止，旧应用保持不变。",
    "too_large": "源码超过设备上限（64KB），已拒绝，旧应用保持不变。",
    "http_fail": "设备下载源码失败（网络或网关地址不可达），旧应用保持不变。",
    "bad_source": "Lua 编译失败（语法错误），设备已回滚，旧应用保持不变。请按速查表修正后重试。",
    # ---- v2 目录包（apps_install）----
    "bad_manifest": "设备取不到或读不懂包清单 _metadata.json（可能网关地址不可达/包没发布成功），"
                    "旧应用保持不变。",
    "bad_files": "包清单里的文件路径非法或文件数量超限，设备拒绝安装，旧应用保持不变。",
    "no_manifest": "包里没有 launcher.json，不符合 ESP-Claw App 包规范，设备拒绝安装。",
    "manifest_field": "launcher.json 字段不合法（schema_version/id/entry/args/order/visible 有错），"
                      "设备拒绝安装。",
    "manifest_invalid": "launcher.json 不是合法 JSON，设备拒绝安装。",
    "entry_missing": "launcher.json 里的 entry 在包里找不到，设备拒绝安装。",
    "pkg_write": "设备写 staging 目录失败（多半是 littlefs 空间不足），旧应用保持不变。",
    "pkg_bad_size": "整包超过设备上限（96KB）或包内文件为空，已拒绝。",
    "bad_pkg": "设备校验包结构失败，已拒绝，旧应用保持不变。",
    # ---- 能力预检（生态互通用）----
    "unsupported_module": "这个包依赖本机没有的模块（生态包里常见 lvgl / storage / json / thread），"
                          "设备在安装阶段就拒绝了，旧应用保持不变。要用得改成 screen/input/touch/sound API 重写。",
    "require_style": "这个包用 require(...) 加载模块，本机不开放 require 加载，设备在安装阶段就拒绝。"
                     "把 require 那一行删掉、直接用全局变量即可。",
}


def _req_json(method: str, path: str, payload: dict | None = None, timeout: float = 20):
    url = path if path.startswith("http") else None
    if url is None:
        raise ValueError("需要绝对地址")
    body = None if payload is None else json.dumps(payload, ensure_ascii=False).encode()
    req = urllib.request.Request(
        url, data=body, method=method,
        headers={"Content-Type": "application/json"} if body else {},
    )
    with _OPENER.open(req, timeout=timeout) as r:
        return json.loads(r.read().decode("utf-8", "replace"))


class PetMiniapp(Star):
    def __init__(self, context: Context, config: dict | None = None):
        super().__init__(context)
        self.config = config or {}
        self.enabled = bool(self.config.get("enabled", True))
        self.gateway = str(self.config.get("gateway_base") or "http://172.18.0.1:8081").rstrip("/")
        self.fallback_sid = str(self.config.get("default_session_id") or "").strip()
        try:
            self.max_bytes = max(1024, min(65536, int(self.config.get("max_code_bytes") or 8192)))
        except (TypeError, ValueError):
            self.max_bytes = 8192
        try:
            self.deploy_timeout = max(20, min(180, int(self.config.get("deploy_timeout") or 60)))
        except (TypeError, ValueError):
            self.deploy_timeout = 60
        # v2：走 /apps/deploy（官方 App 包格式）；关掉则回落旧 /miniapp/deploy（单文件）
        self.use_app_package = bool(self.config.get("use_app_package", True))

        self._tool_on = False
        self._last_deploy: dict = {}

        if self.enabled:
            self._register_tool()
        else:
            logger.info("[pet_miniapp] 配置为关闭：不注册 pet_miniapp_build")

    # ---------------------------------------------------------------- 工具注册
    def _register_tool(self) -> None:
        try:
            mgr = self.context.provider_manager.llm_tools
        except Exception as e:  # noqa: BLE001
            logger.error(f"[pet_miniapp] 拿不到 llm_tools: {e}")
            return
        try:
            mgr.remove_func(TOOL_NAME)      # 热重载时先清旧 handler
        except Exception:  # noqa: BLE001
            pass
        try:
            mgr.add_func(TOOL_NAME, TOOL_ARGS, TOOL_DESC, self._tool_build)
            self._tool_on = True
            logger.info(f"[pet_miniapp] 工具已注册：{TOOL_NAME}")
        except Exception as e:  # noqa: BLE001
            logger.error(f"[pet_miniapp] 注册 {TOOL_NAME} 失败: {e}")

    def _unregister_tool(self) -> None:
        if not self._tool_on:
            return
        try:
            self.context.provider_manager.llm_tools.remove_func(TOOL_NAME)
            logger.info(f"[pet_miniapp] 工具已摘除：{TOOL_NAME}")
        except Exception as e:  # noqa: BLE001
            logger.error(f"[pet_miniapp] 摘除失败: {e}")
        self._tool_on = False

    @filter.on_llm_request()
    async def inject_miniapp_hint(self, event: AstrMessageEvent, req=None):
        """只有话题像"做个应用"时才注入速查表，平时不占 token。"""
        if not self.enabled:
            return
        try:
            text = str(getattr(event, "message_str", "") or "")
        except Exception:  # noqa: BLE001
            return
        if not any(w in text for w in TRIGGER_WORDS):
            return
        block = (
            "【小应用生成约定】\n" + LUA_SDK +
            "\n需要生成时调用 pet_miniapp_build（name + code），code 为完整可执行 Lua。"
        )
        try:
            if isinstance(req, dict):
                req["system_prompt"] = (str(req.get("system_prompt") or "") + "\n\n" + block).strip()
            else:
                base = str(getattr(req, "system_prompt", "") or "")
                setattr(req, "system_prompt", (base + "\n\n" + block).strip())
        except Exception as e:  # noqa: BLE001
            logger.debug(f"[pet_miniapp] 注入速查表失败: {e}")

    async def terminate(self):
        self._unregister_tool()

    # ---------------------------------------------------------------- 会话与网关
    def _sid(self, event) -> str:
        """从事件里取设备会话。

        ★ 2026-11-29 修复（F59）：原实现 `umo.rsplit("!", 1)[-1]` 假设 AstrBot 的
          unified_msg_origin 以 "!" 结尾拼 session_id。实际 AstrBot 的 UMO 是
          `platform:message_type:session_id`（冒号分隔），走 /api/v1/chat 时是
          `api:FriendMessage:xz-s31-fc50` 这种形态 ⇒ rsplit("!") 切不开，
          整个串都不以 "xz-s31-" 开头 ⇒ 返回空 ⇒ 工具回执"当前会话不是桌宠设备…
          请让用户在设备上直接说话"。模型照这句话转述，就变成"我够不着那块屏，
          你得在设备跟前开口跟我说才能装"。设备其实一直在线。
          ⇒ 改为按任意常见分隔符切词，找 xz-s31-* 那一段。
        """
        try:
            umo = str(getattr(event, "unified_msg_origin", "") or "")
        except Exception:  # noqa: BLE001
            umo = ""
        for tok in re.split(r"[!:|/]", umo):
            tok = tok.strip()
            if tok.startswith(DEVICE_SID_PREFIX):
                return tok
        return self.fallback_sid

    async def _sid_auto(self, event) -> str:
        """事件里没设备会话时，问网关要：单设备就自动用，多设备才报错。

        这是"用户其实就在设备跟前说话，但消息从 webchat/api 进来"的兜底路径。
        """
        sid = self._sid(event)
        if sid:
            return sid
        try:
            caps = await self._gw("GET", "/caps", None, 6)
            got = str(caps.get("session_id") or "").strip()
            if got.startswith(DEVICE_SID_PREFIX) and caps.get("online"):
                logger.info(f"[pet_miniapp] sid 兜底命中 /caps: {got}")
                return got
        except Exception as e:  # noqa: BLE001
            logger.debug(f"[pet_miniapp] /caps 兜底失败: {e}")
        try:
            h = await self._gw("GET", "/health", None, 6)
            ids = [s for s in (h.get("sessions") or {}) if str(s).startswith(DEVICE_SID_PREFIX)]
            if len(ids) == 1:
                logger.info(f"[pet_miniapp] sid 兜底命中 /health: {ids[0]}")
                return ids[0]
            if len(ids) > 1:
                logger.warning(f"[pet_miniapp] 有多个设备在线，无法自动选: {ids}")
        except Exception as e:  # noqa: BLE001
            logger.debug(f"[pet_miniapp] /health 兜底失败: {e}")
        return ""

    async def _gw(self, method: str, path: str, payload: dict | None = None,
                  timeout: float = 20):
        return await asyncio.to_thread(
            _req_json, method, self.gateway + path, payload, timeout)

    def _auto_id(self, name: str) -> str:
        """中文名 → 稳定的 ascii id（同名同 id，重复生成会覆盖而不是堆一堆）。"""
        base = re.sub(r"[^a-z0-9]+", "-", (name or "").lower()).strip("-")
        if not base:
            base = "app-" + "".join(f"{ord(c):x}" for c in (name or "x"))[:12]
        return base[:48]

    # ---------------------------------------------------------------- 工具入口
    async def _tool_build(self, event: AstrMessageEvent, *args, **kwargs) -> str:
        if args:
            for arg in args:
                if isinstance(arg, dict):
                    kwargs = {**arg, **kwargs}
        if not self.enabled:
            return json.dumps({"ok": False, "reason": "小应用插件已关闭"}, ensure_ascii=False)

        code = kwargs.get("code")
        if isinstance(code, list):          # 有些模型会把多行拆成数组
            code = "\n".join(str(x) for x in code)
        code = str(code or "")
        # 容忍模型加 Markdown 围栏
        code = re.sub(r"^\s*```[a-zA-Z]*\n", "", code)
        code = re.sub(r"\n```\s*$", "", code)
        name = str(kwargs.get("name") or "小应用").strip()[:24]
        app_id = str(kwargs.get("id") or "").strip().lower() or self._auto_id(name)
        version = str(kwargs.get("version") or "v1").strip() or "v1"

        if not code.strip():
            return json.dumps({"ok": False, "reason": "code 为空，没有生成可执行代码"},
                              ensure_ascii=False)
        if len(code.encode("utf-8")) > self.max_bytes:
            return json.dumps({
                "ok": False,
                "reason": f"生成的源码 {len(code.encode('utf-8'))} B 超过上限 {self.max_bytes} B，"
                          f"请精简后重写（不要拆成多次安装）",
            }, ensure_ascii=False)
        if not _ID_OK.match(app_id):
            app_id = self._auto_id(name)
        if not _VER_OK.match(version):
            version = "v1"

        sid = await self._sid_auto(event)
        if not sid:
            return json.dumps({
                "ok": False,
                "reason": "网关上看不到任何在线桌宠设备（xz-s31-*）。请先确认设备已上电并连上网关，"
                          "或在插件配置里填 default_session_id；不要据此断定用户没在设备跟前。",
            }, ensure_ascii=False)

        payload = {"session_id": sid, "id": app_id, "version": version,
                   "name": name,
                   "description": str(kwargs.get("description") or "").strip()[:120] or f"{name}：Lua 小应用",
                   "code": code,
                   "files": [{"path": "scripts/main.lua", "text": code}],
                   "timeout": self.deploy_timeout}
        path = "/apps/deploy" if self.use_app_package else "/miniapp/deploy"
        try:
            res = await self._gw("POST", path, payload, self.deploy_timeout + 15)
        except urllib.error.HTTPError as e:
            detail = ""
            try:
                detail = e.read().decode("utf-8", "replace")[:200]
            except Exception:  # noqa: BLE001
                pass
            logger.error(f"[pet_miniapp] 网关拒绝 {app_id}: {e.code} {detail}")
            return json.dumps({"ok": False, "reason": f"网关拒绝（HTTP {e.code}）：{detail}"},
                              ensure_ascii=False)
        except Exception as e:  # noqa: BLE001
            logger.error(f"[pet_miniapp] 调用网关失败: {e}")
            return json.dumps({"ok": False, "reason": f"网关不可达（{e}），设备没被操作"},
                              ensure_ascii=False)

        self._last_deploy = {"id": app_id, "name": name, "version": version,
                             "ok": bool(res.get("ok")), "res": res}

        if res.get("reason") == "device_offline":
            return json.dumps({"ok": False, "reason": "桌宠设备当前没连上网关（没上电或 Wi-Fi 断了），"
                                                      "源码已存到网关但没下发"},
                              ensure_ascii=False)
        data = str(res.get("data") or "")
        dev_reason = ""
        try:
            j = json.loads(data) if data.startswith("{") else {}
            dev_reason = str(j.get("reason") or "")
        except Exception:  # noqa: BLE001
            j = {}
        ok = bool(res.get("ok"))
        human = REASON_MAP.get(dev_reason, "")
        if not human and dev_reason.startswith(("unsupported_module", "require_style")):
            mod = dev_reason.split(":", 1)[1] if ":" in dev_reason else ""
            if dev_reason.startswith("require_style"):
                human = (f"包用了 require(\"{mod}\")，本机不开放 require 加载；"
                         f"删掉那行、直接用全局 {mod} 就能跑。设备已拒绝安装，旧应用保持不变。")
            else:
                human = (f"这个包依赖模块 {mod}，本机没有（生态包里常见 lvgl/storage/json/thread）。"
                         "设备在安装阶段就拒绝了，旧应用保持不变；要用得改成 screen/input/touch/sound API。")
        if not human and dev_reason.startswith("commit_"):
            human = f"设备切换包目录失败（{dev_reason}），旧应用保持不变。"
        out = {"ok": ok, "app": {"id": app_id, "name": name, "version": version},
               "device": sid,
               "url": (res.get("published") or {}).get("package_url")
                      or (res.get("published") or {}).get("url", ""),
               "device_said": data[:300]}
        if ok:
            out["message"] = f"已装到设备并跑起来了：{name}（{app_id} / {version}）"
        elif res.get("timeout"):
            out["message"] = "设备收到指令但没在时限内回话（下载或编译可能还在进行），别断言已成功"
        elif human:
            out["message"] = human
        else:
            out["message"] = f"安装没成功：{data or '设备没给原因'}，旧应用保持不变"
        logger.info(f"[pet_miniapp] deploy {app_id} ok={ok} reason={dev_reason}")
        return json.dumps(out, ensure_ascii=False)

    # ---------------------------------------------------------------- 指令
    @filter.command("小应用")
    async def cmd_status(self, _event: AstrMessageEvent):
        yield _event.plain_result(await self._status_text())

    async def _status_text(self) -> str:
        lines = [f"小应用插件：{'开' if self.enabled else '关'}",
                 f"网关：{self.gateway}",
                 f"源码上限：{self.max_bytes} B，回执超时：{self.deploy_timeout}s"]
        try:
            caps = await self._gw("GET", "/caps", None, 8)
        except Exception as e:  # noqa: BLE001
            lines.append(f"网关不可达：{e}")
            return "\n".join(lines)
        if not caps.get("online"):
            lines.append("设备：不在线")
        else:
            tools = [t.get("name") for t in (caps.get("tools") or []) if t.get("name")]
            lines.append(f"设备：{caps.get('session_id')} 在线")
            lines.append("miniapp_install：" + ("有" if "miniapp_install" in tools else "没有（固件未启用运行时）"))
        if self._last_deploy:
            d = self._last_deploy
            lines.append(f"上次下发：{d.get('name')}（{d.get('id')}）→ {'成功' if d.get('ok') else '失败'}")
        return "\n".join(lines)

    @filter.command("小应用开关")
    async def cmd_toggle(self, event: AstrMessageEvent):
        self.enabled = not self.enabled
        if self.enabled:
            self._register_tool()
        else:
            self._unregister_tool()
        yield event.plain_result(f"小应用生成已{'开启' if self.enabled else '关闭'}")

    @filter.command("小应用示例")
    async def cmd_demo(self, event: AstrMessageEvent):
        demo = (
            "local n, t = 0, 0\n"
            "local paused = false\n"
            "function on_start() n, t, paused = 0, 0, false end\n"
            "function on_tick(dt)\n"
            "  t = t + dt\n"
            "  while true do\n"
            "    local k, e = input.pop()\n"
            "    if k == nil then break end\n"
            "    if e == 0 then\n"
            "      if k == 0 then paused = not paused sound.beep(760, 60)\n"
            "      elseif k == 1 then app.exit() end\n"
            "    end\n"
            "  end\n"
            "  if t < 26 then return end\n"
            "  t = 0\n"
            "  screen.begin()\n"
            "  screen.rect(0,0,800,480,0x0E1119)\n"
            "  screen.text(40,40,'COUNTER',20,0xFFFFFF)\n"
            "  screen.text(40,140,tostring(n),40,0x4CD07D)\n"
            "  if paused then screen.text(560,40,'PAUSED',20,0xFFD166) end\n"
            "  screen.present()\n"
            "end\n"
        )
        args = {"name": "计数器", "code": demo, "id": "demo-counter", "version": "v1"}
        res = await self._tool_build(event, **args)
        yield event.plain_result(res)
