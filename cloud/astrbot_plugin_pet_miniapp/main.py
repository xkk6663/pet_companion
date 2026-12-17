# -*- coding: utf-8 -*-
"""一句话生成小应用（astrbot_plugin_pet_miniapp）

链路（v2 官方 App 包，默认）：

    用户："给桌宠做个番茄钟"
        │
    LLM ──pet_miniapp_build──> 本插件（静态预检、自动绘制 64x64 封面、拼 payload）
        │
        └─> POST 网关 /apps/deploy {session_id,id,version,name,files[],timeout}
                │  ① 落盘 static/apps/<id>/{launcher.json,scripts/,assets/icon.jpg,_metadata.json}
                │  ② 下发 action miniapp_apps_install {id,version,name,base_url,size}
                ▼
            设备 miniapp_runtime.c 拉清单 → 逐文件下载到 staging → 校验 + 候选 VM
                │  编译通过后原子切换 /littlefs/apps/<id> 并自动启动
            设备回执 ──> 网关 ──> 本插件 ──> 一句话交回模型

模型只写 scripts/main.lua；launcher.json、_metadata.json 与封面 assets/icon.jpg
都由云端生成（封面 64x64 JPEG，满足固件图标解码缓冲上限）。
配置 use_app_package=false 时回退旧版 /miniapp/deploy（单文件 + miniapp_install）。

设计边界：
  · 插件**不**直接连设备（设备在 NAT 后），只打网关；
  · 生成质量的关键不在代码模板，而在 TOOL_DESC 里的 Lua 接口速查表 ——
    模型看不到固件，只能照这张表写；
  · 设备回 bad_source / no_frame / runtime_not_enabled / unsupported_module 等
    原因时必须原样转述，不许被模型圆成"装好了"。
"""

from __future__ import annotations

import asyncio
import base64
import hashlib
import io
import json
import re
import urllib.error
import urllib.request

try:
    from PIL import Image, ImageDraw, ImageFont
except Exception:  # noqa: BLE001
    Image = ImageDraw = ImageFont = None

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
        云端会自动生成 launcher.json（entry=scripts/main.lua、display_name、catalog）
        并自动绘制 64x64 应用封面 assets/icon.jpg（图标直接取自 name 首字或你传的 cover）。
        **你只写这一段 Lua 源码**，不要自己写 launcher.json / _metadata.json / 图片，也不要写 require 多文件。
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
7.1) **传给 screen.* 的坐标/宽高/半径/字号/线宽请用整数**：浮点位置用 math.floor(x+0.5) 取整；
     例如 screen.circle(math.floor(c.x+0.5), math.floor(c.y+0.5), 14, color)；
     设备端已容错取整，但整数坐标最稳且行为一致；
8) 代码精简：建议 <=8KB；图元 <=128/帧、文本 <=40 条/帧、单条 <=127B；
9) 中文直接写 UTF-8 字符串；整个源码不要 Markdown 围栏、不要 BOM；
10) 音效稀疏：吃到/合并/击中 45~70ms 高音，失败 300~450ms 低音，两次至少隔 50ms；
11) 布局留在 800x480 内，四周至少 8px 安全边；
12) 装好后设备会自己切到这个应用；用户回主界面后可在 APPS 列表里再启动/删除；
13) 应用封面由云端自动生成（64x64 的 assets/icon.jpg，显示在 APPS 列表与商店/管理页）；
    可传 cover 指定封面上的 1 个主题字（如 糖 / 钟 / 蛇 / 算），不传自动取 name 首字；不要自己写画图/图片代码。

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
    {"type": "string", "name": "cover",
     "description": "可选：应用封面上的一枚主字/符号（1 个字符，如 糖 / 钟 / 蛇 / 算）；不填自动取 name 首字。"
                    "云端会据此自动绘制 64x64 的 assets/icon.jpg 并写入 launcher.json，无需生成图片"},
]

_OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))
_ID_OK = re.compile(r"^[a-z0-9][a-z0-9_-]{0,63}$")
_VER_OK = re.compile(r"^[0-9A-Za-z][0-9A-Za-z._-]{0,15}$")
_CN_RE = re.compile(r"[^\x00-\x7f]")

TRIGGER_WORDS = ("小应用", "应用", "小程序", "做个", "生成", "写个", "界面", "游戏", "计时", "番茄钟")

# 设备回执 → 给模型看的人话（关键：不许把它圆成"装好了"）
REASON_MAP = {
    "runtime_not_enabled": "设备已收到并校验了源码，但固件里的 Lua 运行时未启用，"
                           "现在**没有**真正跑起来。旧应用保持不变，请确认固件版本后重试。",
    "bad_hash": "设备下载到的文件 MD5 与清单不一致（多半是下载被截断），旧应用保持不变。",
    "bad_size": "设备拉到的文件长度与清单不一致，安装中止，旧应用保持不变。",
    "too_large": "源码超过设备上限（64KB），已拒绝，旧应用保持不变。",
    "pkg_too_large": "整包超过设备上限（96KB），已拒绝，旧应用保持不变；请精简代码或资源后重试。",
    "http_fail": "设备下载包文件失败（网络或网关地址不可达），旧应用保持不变。",
    "no_len": "设备下载响应缺少长度信息，安装中止，旧应用保持不变。",
    "bad_source": "Lua 编译失败（语法错误），设备已回滚，旧应用保持不变。请按速查表修正后重试。",
    "no_frame": "Lua 编译通过，但 on_tick 没有提交第一帧（缺少 screen.begin()…screen.present()，"
                "或首个 tick 被延迟刷新逻辑挡住），设备已回滚，旧应用保持不变。请把刷新累加器初值设大，"
                "在第一个 on_tick 里立刻画一帧并 present。",
    "no_display": "设备显示当前不可用，无法打开小应用；旧应用保持不变。",
    "not_found": "设备仓库里找不到这个应用（可能已被删除），旧应用保持不变。",
    "busy": "设备正在处理另一个小应用安装/启动，请稍后重试。",
    "timeout": "设备安装超时（下载、编译或首帧提交过慢），结果未确认，请稍后重试。",
    "oom": "设备内存不足，安装中止，旧应用保持不变；请精简代码/资源后重试。",
    # ---- v2 目录包（miniapp_apps_install）----
    "bad_manifest": "设备取不到或读不懂包清单 _metadata.json（可能网关地址不可达/包没发布成功），"
                    "旧应用保持不变。",
    "bad_files": "包清单里的文件路径非法或文件数量超限，设备拒绝安装，旧应用保持不变。",
    "no_manifest": "包里没有 launcher.json，不符合 ESP-Claw App 包规范，设备拒绝安装。",
    "manifest_field": "launcher.json 字段不合法（schema_version/id/entry/args/order/visible 有错），"
                      "设备拒绝安装。",
    "manifest_invalid": "launcher.json 不是合法 JSON，设备拒绝安装。",
    "entry_missing": "launcher.json 里的 entry 在包里找不到，设备拒绝安装。",
    "pkg_write": "设备写 staging 目录失败（多半是 littlefs 空间不足），旧应用保持不变。",
    "bad_pkg": "设备校验包结构失败，已拒绝，旧应用保持不变。",
    # ---- 能力预检（生态互通用）----
    "unsupported_module": "这个包依赖本机没有的模块（生态包里常见 lvgl / storage / json / thread），"
                          "设备在安装阶段就拒绝了，旧应用保持不变。要用得改成 screen/input/touch/sound API 重写。",
    "require_style": "这个包用 require(...) 加载模块，本机不开放 require 加载，设备在安装阶段就拒绝。"
                     "把 require 那一行删掉、直接用全局变量即可。",
}

_REQUIRE_RE = re.compile(r"(^|[^\w.])require\s*\(")
_BANNED_NS_RE = re.compile(r"(^|[^\w.])(io|os|debug|package|coroutine)\s*\.")
_LOCAL_TICK_RE = re.compile(r"(?m)^\s*local\s+function\s+on_tick\s*\(")
_GLOBAL_TICK_RE = re.compile(r"(?m)^\s*function\s+on_tick\s*\(")


def _precheck_code(code: str) -> str:
    """在调用网关之前做便宜的静态检查，把可预见的设备侧拒绝挡在云端。

    只做确定性的结构性检查（避免误杀正常代码）；返回非空字符串表示需要模型修正。
    """
    if _LOCAL_TICK_RE.search(code):
        return ("on_tick 写成了 local function on_tick（局部函数，运行时的全局查找看不到）；"
                "请去掉 local，改成全局的 function on_tick(dt)。")
    if not _GLOBAL_TICK_RE.search(code):
        return "缺少全局 function on_tick(dt)；每帧刷新逻辑必须定义在这个全局函数里。"
    if _REQUIRE_RE.search(code):
        return ("源码里出现了 require(...)：设备不开放 require 加载，只提供 screen/input/touch/sound/app "
                "全局 API；请删掉 require 并直接用这些全局 API 重写。")
    m = _BANNED_NS_RE.search(code)
    if m:
        return (f"源码里用了禁用的模块 {m.group(2)}.*：设备沙箱不提供 io/os/debug/package/coroutine；"
                "请只用速查表里的 screen/input/touch/sound/app API 和 Lua 基础库（math/string/table/utf8）。")
    if "screen.begin" not in code or "screen.present" not in code:
        return ("缺少 screen.begin()/screen.present() 配对；必须在 on_tick 里成对调用，"
                "否则首帧无法提交（设备会回 no_frame）。")
    return ""


_COVER_THEMES = [
    (("糖", "candy", "甜", "果", "蛋糕", "dessert"), (255, 107, 129), (255, 184, 107)),
    (("贪吃", "蛇", "snake"), (16, 185, 129), (134, 239, 172)),
    (("2048", "数独", "数字", "棋", "牌", "拼图"), (245, 158, 11), (253, 230, 138)),
    (("打砖", "breakout", "砖", "弹球"), (59, 130, 246), (34, 211, 238)),
    (("计时", "倒计时", "时钟", "钟", "番茄", "timer", "clock"), (99, 102, 241), (192, 132, 252)),
    (("音乐", "钢琴", "节拍", "歌", "music", "piano"), (236, 72, 153), (251, 113, 133)),
    (("天气", "日历", "温度", "晴", "weather"), (14, 165, 233), (56, 189, 248)),
    (("计算", "工具", "清单", "待办", "备忘", "便签", "记数"), (20, 184, 166), (94, 234, 212)),
    (("游戏", "接", "飞", "跳", "跑", "射", "战", "迷", "鸟", "龙", "猫", "鱼", "game"), (249, 115, 22), (251, 191, 36)),
]
_COVER_DEFAULT = [
    ((59, 130, 246), (139, 92, 246)),
    ((14, 165, 233), (34, 211, 238)),
    ((236, 72, 153), (251, 146, 60)),
    ((16, 185, 129), (56, 189, 248)),
    ((124, 58, 237), (236, 72, 153)),
]
_COVER_FONTS = [
    "/usr/share/fonts/opentype/noto/NotoSansCJK-Bold.ttc",
    "/usr/share/fonts/opentype/noto/NotoSerifCJK-Bold.ttc",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
]


def _cover_theme(name: str, app_id: str):
    key = (name + " " + app_id).lower()
    for words, c1, c2 in _COVER_THEMES:
        if any(w in key for w in words):
            return c1, c2
    idx = int(hashlib.md5((name or app_id).encode("utf-8")).hexdigest()[:8], 16) % len(_COVER_DEFAULT)
    return _COVER_DEFAULT[idx]


def _load_cover_font(size: int):
    if ImageFont is None:
        return None
    for path in _COVER_FONTS:
        try:
            return ImageFont.truetype(path, size)
        except Exception:  # noqa: BLE001
            continue
    return None


def _make_cover(name: str, app_id: str, glyph: str = "") -> bytes | None:
    """云端绘制 64x64 应用封面 JPEG（assets/icon.jpg），不依赖外部图片服务。

    设备端 miniapp_icon.c 只按 64x64 展示且解码缓冲上限为 64*64*8（RGB888 最多
    约 104x104），因此这里先 128x128 超采样绘制，再 LANCZOS 缩到 64x64 输出，
    既清晰又能被固件稳定解码。
    """
    if Image is None:
        return None
    # 1) 主字：优先用模型给的 cover（限制 1 字符），否则取应用名首字；剔除 emoji/空白
    g = str(glyph or "").strip()
    if not g:
        g = (name or app_id or "A").strip()[:1]
    chars = [ch for ch in g if ch.strip() and ord(ch) <= 0xFFFF and not (0x1F000 <= ord(ch) <= 0x1FAFF)]
    g = (chars[0] if chars else (name or app_id or "A").strip()[:1]) or "A"
    c1, c2 = _cover_theme(name, app_id)
    W = H = 128
    img = Image.new("RGB", (W, H), c1)
    px = img.load()
    # 2) 对角/纵向渐变底
    for y in range(H):
        for x in range(W):
            t = min(1.0, max(0.0, (x * 0.35 + y * 0.65) / (W * 0.35 + H * 0.65)))
            px[x, y] = (
                int(c1[0] + (c2[0] - c1[0]) * t),
                int(c1[1] + (c2[1] - c1[1]) * t),
                int(c1[2] + (c2[2] - c1[2]) * t),
            )
    # 3) 半透明装饰圆与高光
    over = Image.new("RGBA", (W, H), (255, 255, 255, 0))
    dr = ImageDraw.Draw(over)
    dr.ellipse((76, -34, 164, 54), fill=(255, 255, 255, 46))
    dr.ellipse((-42, 78, 52, 172), fill=(255, 255, 255, 34))
    dr.ellipse((96, 92, 120, 116), fill=(255, 255, 255, 58))
    dr.ellipse((16, 14, 32, 30), fill=(255, 255, 255, 72))
    dr.rounded_rectangle((3, 3, W - 4, H - 4), radius=26, outline=(255, 255, 255, 64), width=2)
    img = Image.alpha_composite(img.convert("RGBA"), over).convert("RGB")
    # 4) 居中主字（带轻微投影）
    dr = ImageDraw.Draw(img)
    font = _load_cover_font(82 if ord(g) > 127 else 78)
    if font is None:
        font = ImageFont.load_default() if ImageFont is not None else None
    if font is not None:
        bbox = dr.textbbox((0, 0), g, font=font)
        tw, th = bbox[2] - bbox[0], bbox[3] - bbox[1]
        tx = (W - tw) / 2 - bbox[0]
        ty = (H - th) / 2 - bbox[1] - 2
        # 投影
        dr.text((tx + 2, ty + 3), g, font=font, fill=(30, 22, 40))
        dr.text((tx, ty), g, font=font, fill=(255, 255, 255))
        # 底部一道短高光
        dr.rounded_rectangle((W / 2 - 14, 104, W / 2 + 14, 108), radius=2, fill=(255, 255, 255))
    img = img.resize((64, 64), Image.Resampling.LANCZOS)
    buf = io.BytesIO()
    img.save(buf, "JPEG", quality=90, optimize=True, progressive=False, subsampling=0)
    return buf.getvalue()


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
            base = "app-" + hashlib.md5((name or "x").encode("utf-8")).hexdigest()[:8]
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
        code = str(code or "").lstrip("\ufeff")
        # 容忍模型加 Markdown 围栏（含 ```lua / ```Lua 以及首尾空白）
        code = re.sub(r"^\s*```[a-zA-Z0-9_-]*\s*\n?", "", code)
        code = re.sub(r"\n?```\s*$", "", code)
        code = code.strip() + "\n"
        name = str(kwargs.get("name") or "小应用").strip()[:24] or "小应用"
        app_id = str(kwargs.get("id") or "").strip().lower() or self._auto_id(name)
        version = str(kwargs.get("version") or "v1").strip() or "v1"

        if not code.strip():
            return json.dumps({"ok": False, "reason": "code 为空，没有生成可执行代码"},
                              ensure_ascii=False)
        code_bytes = len(code.encode("utf-8"))
        if code_bytes > self.max_bytes:
            return json.dumps({
                "ok": False,
                "reason": f"生成的源码 {code_bytes} B 超过上限 {self.max_bytes} B，"
                          f"请精简后重写（不要拆成多次安装）",
            }, ensure_ascii=False)
        pre_err = _precheck_code(code)
        if pre_err:
            logger.warning(f"[pet_miniapp] 预检拒绝 {app_id}: {pre_err[:120]}")
            return json.dumps({"ok": False, "reason": "预检未通过（尚未下发到设备）：" + pre_err},
                              ensure_ascii=False)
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

        # 云端顺手生成应用封面（assets/icon.jpg），随包发布并写入 launcher.json.icon
        cover_bytes = None
        if self.use_app_package and Image is not None:
            try:
                cover_bytes = _make_cover(name, app_id, str(kwargs.get("cover") or ""))
            except Exception as e:  # noqa: BLE001
                logger.warning(f"[pet_miniapp] 生成封面失败（不阻断安装）: {e}")
        files = [{"path": "scripts/main.lua", "text": code}]
        if cover_bytes:
            files.append({"path": "assets/icon.jpg",
                          "base64": base64.b64encode(cover_bytes).decode("ascii")})
            logger.info(f"[pet_miniapp] 自动封面 {app_id}: {len(cover_bytes)} B (assets/icon.jpg)")
        payload = {"session_id": sid, "id": app_id, "version": version,
                   "name": name,
                   "description": str(kwargs.get("description") or "").strip()[:120] or f"{name}：Lua 小应用",
                   "code": code,
                   "files": files,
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
        if res.get("reason") == "device_no_app_package":
            return json.dumps({"ok": False, "reason": "设备固件不支持 v2 应用包安装（缺少 "
                                                      "miniapp_apps_install 工具），源码已发布到网关但"
                                                      "没有下发；请先升级设备固件。"},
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
        out = {"ok": ok, "app": {"id": app_id, "name": name, "version": version,
                                "cover": "assets/icon.jpg" if cover_bytes else ""},
               "device": sid,
               "url": (res.get("published") or {}).get("package_url")
                      or (res.get("published") or {}).get("url", ""),
               "device_said": data[:300]}
        if ok:
            out["message"] = (f"已装到设备并跑起来了：{name}（{app_id} / {version}）"
                              + ("，封面已生成" if cover_bytes else ""))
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
            lines.append("App 包安装：" + ("有（miniapp_apps_install，v2 生态包）"
                                          if "miniapp_apps_install" in tools
                                          else "没有（固件不支持 v2 包安装）"))
            lines.append("单文件安装：" + ("有（miniapp_install）"
                                          if "miniapp_install" in tools
                                          else "没有（固件未启用运行时）"))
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
