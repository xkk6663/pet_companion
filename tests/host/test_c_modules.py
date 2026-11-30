"""设备侧纯逻辑模块的 host 单测：用本机 gcc 真编译真跑（同一份 .c，不复制实现）。

CI runner 自带 gcc；覆盖 components/mcu_* 下的纯 C 模块：
  - avi_mjpeg_muxer/demuxer（文件头注释就写明"纯 C99、可脱离 IDF 单测"）
  - mcu_ringbuf（只依赖 libc）
  - mcu_breath_sync（只依赖 stdint）
  - mcu_text_paging（header-only UTF-8 分页）
  - mcu_rgb565_bmp（RGB565 → BMP 纯编码）
  - mcu_static_pool（bump 分配/对齐/耗尽；带最小 ESP-IDF stub）
  - face_quality（仍留在 main，只依赖 face_service.h 的类型）
"""
from __future__ import annotations

import os
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
HOST = ROOT / "tests" / "host"
EXE = ".exe" if os.name == "nt" else ""


def _gcc() -> str:
    gcc = shutil.which("gcc")
    if not gcc:
        pytest.fail("找不到 gcc：host C 用例需要本机编译器（CI runner 自带）")
    return gcc


def _build(tmp_path: Path, name: str, sources: list[Path], includes: list[Path]) -> Path:
    exe = tmp_path / (name + EXE)
    cmd = [_gcc(), "-std=c99", "-Wall", "-Wextra", "-O1"]
    for inc in includes:
        cmd += ["-I", str(inc)]
    cmd += [str(s) for s in sources]
    cmd += ["-o", str(exe)]
    proc = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
    if proc.returncode != 0:
        pytest.fail(f"{name} 编译失败：\n{proc.stdout}\n{proc.stderr}")
    return exe


def _run(exe: Path, *args: str) -> None:
    proc = subprocess.run([str(exe), *args], cwd=exe.parent,
                          capture_output=True, text=True)
    if proc.returncode != 0:
        pytest.fail(f"{exe.name} 失败（exit={proc.returncode}）：\n"
                    f"{proc.stdout}\n{proc.stderr}")


@pytest.mark.offline
def test_avi_muxer_demuxer_roundtrip(tmp_path):
    exe = _build(
        tmp_path, "avi_roundtrip",
        [ROOT / "components/mcu_avi_mjpeg/test/test_avi_roundtrip.c",
         ROOT / "components/mcu_avi_mjpeg/src/avi_mjpeg_muxer.c",
         ROOT / "components/mcu_avi_mjpeg/src/avi_mjpeg_demuxer.c"],
        [ROOT / "components/mcu_avi_mjpeg/include"])
    _run(exe, str(tmp_path / "out.avi"), str(tmp_path / "abort.avi"))


@pytest.mark.offline
def test_static_pool_bump_alloc(tmp_path):
    exe = _build(
        tmp_path, "static_pool_test",
        [ROOT / "components/mcu_static_pool/test/test_static_pool.c",
         ROOT / "components/mcu_static_pool/src/static_pool.c"],
        [ROOT / "components/mcu_static_pool/include",
         ROOT / "components/mcu_static_pool/test/stubs"])
    _run(exe)


@pytest.mark.offline
def test_ringbuf_host_cases(tmp_path):
    exe = _build(
        tmp_path, "ringbuf_test",
        [ROOT / "components/mcu_ringbuf/test/test_ringbuf.c",
         ROOT / "components/mcu_ringbuf/src/ringbuf.c"],
        [ROOT / "components/mcu_ringbuf/include"])
    _run(exe)


@pytest.mark.offline
def test_face_quality_thresholds(tmp_path):
    exe = _build(
        tmp_path, "face_quality_test",
        [HOST / "test_face_quality.c", ROOT / "main/middleware/camera/face_quality.c"],
        [HOST / "stubs", ROOT / "main/middleware/camera"])
    _run(exe)


@pytest.mark.offline
def test_breath_sync_spec(tmp_path):
    """同步呼吸灯规范：LUT 校验和必须 0x51521FF6，且 12 条验收向量逐条对上。

    这台设备（以及以后任何一台并排摆放的设备）能不能"同相"，全押在这张表上；
    表被手改过的话灯照样会呼吸，只是两台永远对不齐——所以必须进回归。
    """
    exe = _build(
        tmp_path, "breath_test",
        [ROOT / "components/mcu_breath_sync/test/test_breath_sync.c",
         ROOT / "components/mcu_breath_sync/src/breath_sync.c"],
        [ROOT / "components/mcu_breath_sync/include"])
    _run(exe)


@pytest.mark.offline
def test_text_paging_boundaries(tmp_path):
    exe = _build(
        tmp_path, "text_paging_test",
        [ROOT / "components/mcu_text_paging/test/test_text_paging.c"],
        [ROOT / "components/mcu_text_paging/include"])
    _run(exe)


@pytest.mark.offline
def test_rgb565_bmp_encoding(tmp_path):
    exe = _build(
        tmp_path, "rgb565_bmp_test",
        [ROOT / "components/mcu_rgb565_bmp/test/test_rgb565_bmp.c",
         ROOT / "components/mcu_rgb565_bmp/src/mcu_rgb565_bmp.c"],
        [ROOT / "components/mcu_rgb565_bmp/include"])
    _run(exe)
