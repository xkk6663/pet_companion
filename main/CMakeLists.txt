## ============================================================================
##  S18：小应用显示后端二选一（编译期）
##    y = 官方 lua_module_display（span 光栅器 + 面板 fb 零拷贝）
##    n = 旧的 mi_display.c 兼容 facade（LVGL 图元回放，3~6 fps）
##  两者都定义 luaopen_display，必须只编一个，否则符号冲突。
## ============================================================================
set(MI_DISPLAY_SRCS
    ## RAW 上屏通道 + display_service 子集 + cap_lua 垫片：两种后端共用
    "middleware/miniapp/display_port/mi_disp_rawp.c"
    "middleware/miniapp/display_port/mi_disp_service.c"
    "middleware/miniapp/display_port/mi_cap_lua.c")
if(CONFIG_MI_DISPLAY_BACKEND_OFFICIAL)
    list(APPEND MI_DISPLAY_SRCS
        ## ---- 官方源码（原样拷贝，只打了 display_core 的 external_fb patch）----
        "middleware/miniapp/display/display_color.c"
        "middleware/miniapp/display/display_dirty.c"
        "middleware/miniapp/display/display_raster.c"
        "middleware/miniapp/display/display_text.c"
        "middleware/miniapp/display/display_bitmap.c"
        "middleware/miniapp/display/display_core.c"
        "middleware/miniapp/display/lua_module_display.c"
        ## ---- lua_module_image 桩：screen:image() 一期 not supported（S18 D2）----
        "middleware/miniapp/display_port/mi_lua_image.c")
else()
    list(APPEND MI_DISPLAY_SRCS "middleware/miniapp/mi_display.c")
endif()

idf_component_register(SRCS
                        "app/main.c"
                        ## ---- L1 平台层（换板/换屏唯一入口；只此一处认识板级包）----
                        "platform/port_display.c"
                        "platform/port_shell.c"
                        "platform/port_storage.c"
                        "platform/port_time.c"
                        "platform/port_bus.c"
                        "platform/port_audio.c"
                        "platform/port_camera.c"
                        "platform/port_adc.c"
                        "platform/port_sd.c"
                        "middleware/audio/audio_service.c"
                        ## ---- 双麦前端（BSS 直通 / GSC 波束成形）----
                        "middleware/audio/mic_frontend.c"
                        ## ---- REC 双麦可视化：RMS/dBFS + 32 频带 FFT + 本地 VAD 代理 ----
                        "middleware/audio/mic_monitor.c"
                        ## ---- S10 P1/P4：VAD 常开闸门（默认关闭）+ 事件切片上行 ----
                        "middleware/audio/mic_gate.c"
                        "middleware/ai/slice_client.c"
                        "middleware/audio/rec_local_service.c"
                        "middleware/audio/media_player_service.c"
                        ## ---- A2DP Source 移植：蓝牙底座 + 推流管线 + LRC 解析 ----
                        "middleware/bluetooth/bt_audio_service.c"
                        "middleware/bluetooth/bt_push_service.c"
                        "middleware/audio/lrc_service.c"
                        "middleware/ai/xiaozhi_service.c"
                        ## ---- S9 桌宠伴侣：云端长连接 / 语音上行 / 下行事件分发 / 云端媒体 ----
                        "middleware/ai/ws_client.c"
                        "middleware/ai/voice_service.c"
                        "middleware/ai/event_bus.c"
                        "middleware/ai/cloud_media_service.c"
                        "middleware/ai/ai_light.c"
                        "middleware/ai/ai_speaker.c"
                        "middleware/ai/ai_camera.c"
                        "middleware/ai/ai_device.c"
                        ## ---- S12：云端下发 Lua 小应用（MCP 工具 + 运行时入口）----
                        "middleware/ai/ai_miniapp.c"
                        ## ---- S12 M1：Lua 运行时（VM / 20ms 节拍）+ 屏幕绑定 ----
                        "middleware/miniapp/miniapp_runtime.c"
                        "middleware/miniapp/miniapp_screen.c"
                        ## ---- S12 M2-1：仓库（littlefs 目录化 + SD 导入源）----
                        "middleware/miniapp/miniapp_store.c"
                        ## ---- S17：生态包（claw 运行时）—— DFN 字体 / display facade / 模块层 / 商店 / 图标 ----
                        "middleware/miniapp/mi_dfn.c"
                        ${MI_DISPLAY_SRCS}
                        "middleware/miniapp/mi_modules.c"
                        "middleware/miniapp/miniapp_catalog.c"
                        "middleware/miniapp/miniapp_icon.c"
                        ## ---- S12 M2-2：内置示例应用（源码嵌入 flash）----
                        "middleware/miniapp/miniapp_builtin.c"
                        "middleware/ai/ai_stack.c"
                        "middleware/ai/web_business_endpoints.c"
                        "middleware/ai/ai_action_endpoints.c"
                        "middleware/ai/ai_punch.c"
                        "middleware/ai/ai_action.c"
                        "middleware/ai/ai_music.c"
                        "middleware/ai/music_source.c"
                        "middleware/ai/music_lib.c"
                        "middleware/periph/safe_reboot.c"
                        "middleware/periph/boot_guard.c"
                        "middleware/periph/flash_guard.c"
                        "middleware/net/wifi_manager.c"
                        "middleware/net/net_time_service.c"
                        ## ---- §74：网页管理端（APSTA 热点/局域网浏览器管理）----
                        "middleware/net/web_action.c"
                        "middleware/net/web_server.c"
                        ## ---- §76：设备端真实界面抓取（RGB framebuffer → BMP/JPEG）----
                        "middleware/net/screen_shot.c"
                        "middleware/periph/fs_service.c"
                        "middleware/periph/sdcard_service.c"
                        "middleware/periph/led_service.c"
                        ## ---- 陪伴时长累计存档（按日期分桶写 SD，离线也照记）----
                        "middleware/periph/companion_stats.c"
                        ## ---- 同步呼吸灯：components/mcu_breath_sync（绝对 UTC 纯函数）----
                        "middleware/periph/button_service.c"
                        ## ---- S8-1：人脸库（特征索引落盘；不依赖 esp-dl）----
                        "middleware/face_db/face_db.c"
                        "middleware/camera/punch_watermark.c"
                        "middleware/camera/camera_service.c"
                        "middleware/camera/ov3660_fmt.c"
                        "middleware/camera/capture_service.c"
                        "middleware/camera/viewfinder.c"
                        ## ---- S8-1：人脸框质量门槛（UI 引导 + S8-2 录入/打卡共用同一份判据）----
                        "middleware/camera/face_quality.c"
                        "middleware/camera/face_service.cpp"
                        "middleware/camera/face_recog_service.cpp"
                        ## ---- S8-2：JPEG 软编码（打卡照片 + 人脸底片共用一个常驻编码器）----
                        "middleware/camera/jpeg_util.c"
                        ## ---- S8-2b/S8-3：打卡落盘（RC 校验 + 冷却 + 流水 CSV + 清空）----
                        "middleware/camera/punch_service.c"
                        "middleware/media/file_mgr_service.c"
                        "middleware/media/record_video_service.c"
                        "middleware/media/wallpaper_service.c"
                        "ui/ui_manager/page_manager.c"
                        "ui/ui_bridge.c"
                        "ui/overlay_manager.c"
                        "ui/ui_common.c"
                        "ui/punch_watermark_ui.c"
                        "ui/page_splash.c"
                        "ui/page_main.c"
                        ## ---- S12 A：小应用宿主页（场景渲染 + 长按退出）----
                        "ui/page_miniapp.c"
                        ## ---- S17：独立商店页（生态目录 / 安装 / 打开）----
                        "ui/page_store.c"
                        ## ---- S12 M2-1：小应用仓库（littlefs 目录化 / SD 导入）----
                        "ui/tab_record.c"
                        "ui/pet_overlay.c"
                        "ui/ui_binfont.c"
                        ## ---- 拼音候选字：LVGL 默认表是繁体，换成 t2s 简体表 ----
                        "ui/pinyin_dict_simp.c"
                        "ui/tab_camera.c"
                        "ui/tab_video.c"
                        "ui/tab_files.c"
                        "ui/tab_music.c"
                        "ui/tab_sys_entry.c"
                        ## ---- S12 B1：APPS tab（Lua 小应用区入口）----
                        "ui/tab_apps.c"
                        "ui/overlay_wallpaper.c"
                        "ui/page_wifi.c"
                        "ui/page_rgb.c"
                        "ui/page_system.c"
                        ## ---- A2DP：SYS > Bluetooth 子页面（电源/搜索/连接/断开）----
                        "ui/page_bluetooth.c"
                        ## ---- S8-1：人脸库管理页（SYS 页入口，页栈子页）----
                        "ui/page_face.c"
                        "ui/overlay_wp_particles.c"
                        "ui/fonts/lv_font_digital_96.c"
                        "ui/fonts/lv_font_cn_20.c"
                        "ui/fonts/lv_font_cn_30.c"
                        "ui/fonts/lv_font_cn_45.c"
                        ## ---- 桌宠浮窗专用小字模（S14）：标题 40 / 状态与心情 20 ----
                        "ui/fonts/lv_font_pet_title_40.c"
                        "ui/fonts/lv_font_pet_ui_20.c"
                      INCLUDE_DIRS "."
                                    "ui"
                                    "ui/ui_manager"
                                    "middleware"
                                    "middleware/audio"
                                    "middleware/bluetooth"
                                    "middleware/ai"
                                    "middleware/net"
                                    "middleware/periph"
                                    "middleware/face_db"
                                    "middleware/camera"
                                    "middleware/miniapp"
                                    ## ---- S18：官方 display 源码 + 适配层头文件 ----
                                    "middleware/miniapp/display"
                                    "middleware/miniapp/display_port"
                                    "middleware/miniapp/display_port/include"
                      ## ---- §74：管理端单页 HTML 内嵌（符号 _binary_index_html_*）----
                      EMBED_FILES "web/index.html"
                                     ## ★ 内置 4 个 app 的 64×64 封面（符号 _binary_icon_<id>_jpg_*）
                                     ##   列表页 mi_icon_get() 找不到 SD/本地 icon.jpg 时直接用它，
                                     ##   避免首次进 APPS 页为内置 app 去联网拉图标（会把 LVGL 卡住 15 s）。
                                     "miniapps/icons/icon_snake.jpg"
                                     "miniapps/icons/icon_g2048.jpg"
                                     "miniapps/icons/icon_breakout.jpg"
                                     "miniapps/icons/icon_probe.jpg"
                      ## ---- S12 M2-2：内置 Lua 示例（符号 _binary_<name>_lua_start）----
                      EMBED_TXTFILES "miniapps/snake.lua"
                                     "miniapps/g2048.lua"
                                     "miniapps/breakout.lua"
                                     "miniapps/probe.lua"
                      PRIV_REQUIRES esp_littlefs esp_wifi esp_event esp_netif nvs_flash esp_timer lwip
                                    ## ★ 串口命令行（port_shell.c）需要 UART 驱动头
                                    esp_driver_uart
                                    ## ★ S9 桌宠：单一 WebSocket 长连接（ws_client.c）——
                                    ##   组件已在依赖树里（esp_websocket_client v1.8.0），这里只声明依赖
                                    esp_websocket_client
                                    esp_http_client esp_http_server cjson mbedtls zlib esp_video esp_cam_sensor esp32_s31_korvo_1
                                    ## ★ §76：screen_shot.c 直接 include esp_lcd_panel_rgb.h
                                    esp_lcd
                                    ## ★ 同步呼吸灯：led_service 直接驱动 WS2812（不再走 led_indicator 的
                                    ##   blink 引擎），需要 led_strip 的 set_pixel/refresh。
                                    ##   写全名（managed component 的注册名），不依赖短名别名
                                    espressif__led_strip
                                    esp_driver_jpeg
                                    ## ★ §73.27：esp_crt_bundle.h 在 esp-tls（点歌搜索 TLS 验证）
                                    ## ---- §60 异族模型（vendor 本地组件，SDCARD 模式）----
                                    hand_detect hand_gesture_recognition
                                    ## ★ §62 阉割 POSE：coco_pose 组件已删除，不再 REQUIRES。
                                    ## ---- S5 M2/M3：MP3 播放 + 小智对话（组件名以拉取后为准）----
                                    esp_player esp_audio_render esp_extractor esp_audio_codec
                                    media_lib_sal gmf_core gmf_audio gmf_io
                                    ## ---- S12 M1：Lua 5.4.4 VM（components/lua 本地组件）----
                                    lua
                                    ## ---- S18：官方 display_text 只要 24 号内置 ASCII 字库 ----
                                    esp_painter
                                    ## ---- P0：自研可复用组件（可独立拖入其它工程）----
                                    mcu_avi_mjpeg mcu_breath_sync mcu_text_paging
                                    mcu_rgb565_bmp mcu_ringbuf mcu_static_pool
                                    av_processor gmf_ai_audio esp-sr esp_xiaozhi esp-tls
                                    fatfs sdmmc
                                    ## ---- A2DP Source 移植：esp_bt_audio 自带 gmf_core/gmf_io/esp_audio_codec，
                                    ##      bt 提供 esp_bt.h / esp_bt_main.h（bluedroid 协议栈本体）
                                    ##      esp_coex 提供 esp_coexist.h（开 BT 时射频偏向蓝牙）
                                    esp_bt_audio bt esp_coex)

# 路径拼接的 snprintf（"root/id" 落 256 字节缓冲）会被 GCC 保守推断为可能截断；
# root 都是固定短常量，这里只降级该告警，全局 -Werror 策略不变。
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-format-truncation)

# =============================================================================
#  ★★ OV3660 **私有**寄存器表（2026-09-25，S2-0 运行时切格式用）
#
#  为什么需要：运行时切传感器格式只能走 esp_video 的私有 ioctl VIDIOC_S_SENSOR_FMT，
#  而它要求一份**带 regs 指针**的完整 `esp_cam_sensor_format_t` ——
#  因为 `ov3660_set_format()` 会把 format->regs 强转成 `ov3660_reginfo_t *` 去写寄存器。
#  那份寄存器表在 esp_cam_sensor 的 `sensors/ov3660/private_include/` 里，**不对外导出**；
#  BSP（bsp_camera.c 只导出 bsp_camera_start）与 esp_video 也都不暴露 sensor 句柄，
#  userspace 无法用 esp_cam_sensor_query_format() 枚举拿到它。
#  ⇒ 只能把该目录**加进本组件的私有 include 路径**，由 middleware/camera/ov3660_fmt.c 引用。
#
#  ★ 设计选择：**引用**（而不是复制 10.5 KB 寄存器值）。
#    复制会**静默过期**（供应商改时序我们不知道，画面悄悄变差）；
#    引用则在供应商改动时**编译期大声报错**，逼我们同步。详见 ov3660_fmt.h 文件头。
#
#  ★ 为什么用 target_include_directories 而不是 PRIV_INCLUDE_DIRS：
#    后者会触发 IDF 的 component_validation 警告
#    （"Private include directory ... belongs to component esp_cam_sensor"）。
#    那个警告在这里是**预期中的**：我们正是要引用它的私有表。
# =============================================================================
target_include_directories(${COMPONENT_LIB} PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}/../managed_components/espressif__esp_cam_sensor/sensors/ov3660/private_include")

# =============================================================================
#  ★ mcp-c-sdk × GCC 15.2 兼容补丁（2026-09-26，build 实报）
#
#  现象：espressif__mcp-c-sdk 里 8+ 处 `strncpy(dst, src, sizeof(dst) - 1)` 模式
#        （截断+手动补 NUL 的合法写法）触发 GCC 15 新的 -Wstringop-truncation，
#        而 IDF 全局 -Werror 把它升级成 error ⇒ 编译失败。
#        该组件按老 GCC 发布；IDF 自带组件全部为 GCC 15.2 适配过，无此问题。
#  处置：对**整个组件**把该告警从 -Werror 降回 warning（同 IDF 自己的
#        -Wno-error=deprecated-declarations 惯例），不逐个改 managed 源码
#        （重新求解会被冲掉）。仅此一个组件、仅此一个告警，影响面最小。
#  依赖：main 在组件拓扑序的最后（依赖 esp_xiaozhi→mcp-c-sdk），
#        此时 mcp 的 target 已注册，可安全 target_compile_options。
# =============================================================================
idf_component_get_property(_mcp_lib espressif__mcp-c-sdk COMPONENT_LIB)
if(_mcp_lib)
    target_compile_options(${_mcp_lib} PRIVATE -Wno-error=stringop-truncation)
else()
    message(WARNING "mcp-c-sdk target not found; GCC15 strncpy patch skipped")
endif()

# =============================================================================
#  ★ A2DP 移植：bluedroid / esp_bt_audio × GCC 15.2 兼容补丁（§6-R4）
#
#  现象：bluedroid 老源码大量 `strncpy(dst, src, sizeof(dst) - 1)` 截断写法，
#        GCC 15 的 -Wstringop-truncation 在 IDF 全局 -Werror 下直接编译失败。
#  处置：与上面 mcp 先例一致 —— 只对这两个组件的 target 把该告警降回 warning，
#        不全局开 CONFIG_COMPILER_DISABLE_DEFAULT_ERRORS（那会掩盖全工程的告警）。
# =============================================================================
idf_component_get_property(_bt_lib bt COMPONENT_LIB)
if(_bt_lib)
    target_compile_options(${_bt_lib} PRIVATE -Wno-error=stringop-truncation)
endif()

idf_component_get_property(_bt_audio_lib esp_bt_audio COMPONENT_LIB)
if(_bt_audio_lib)
    target_compile_options(${_bt_audio_lib} PRIVATE -Wno-error=stringop-truncation)
endif()



# =============================================================================
#  本地密钥注入（编译期宏）—— 和风天气 API Key / API Host
#
#  设计意图（红线）：
#    API Key **绝不写进任何被 git 跟踪的源码**。它只存在于环境变量里
#    （由 tools/idf_env.local.ps1 提供，该文件已被 .gitignore 忽略），
#    构建时在这里被读出来，转成本组件私有的 -D 编译宏。
#
#  未注入时：源码 net_time_service.h 的 #ifndef 占位宏生效，
#            行为与"没配 key"完全一致（打印 not configured 并跳过天气）。
#
#  ⚠ 重要（踩坑记录 F18）：
#    CMake 的 $ENV{} 只在 **configure 阶段**求值一次。若只改环境变量而直接
#    增量构建，build.ninja 里会一直沿用 **旧值**，表现为"配置明明改了、
#    固件里还是旧域名字符串"。
#    因此下面用 idf_build_set_property 把这两个值登记为 build property，
#    并在 tools/build.ps1 / flash.ps1 里改成"默认先 reconfigure"，
#    双保险避免静默使用旧值。
# =============================================================================

set(_qwx_key  "$ENV{QWEATHER_KEY}")
set(_qwx_host "$ENV{QWEATHER_API_HOST}")
set(_qwx_loc  "$ENV{QWEATHER_LOC_ID}")

if(NOT _qwx_key STREQUAL "")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        "QWEATHER_KEY=\"${_qwx_key}\"")
    string(LENGTH "${_qwx_key}" _qwx_key_len)
    message(STATUS "QWEATHER_KEY: injected from environment (len=${_qwx_key_len}, value hidden)")
else()
    message(STATUS "QWEATHER_KEY: not set, weather disabled (placeholder kept)")
endif()

if(NOT _qwx_host STREQUAL "")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        "QWEATHER_API_HOST=\"${_qwx_host}\"")
    message(STATUS "QWEATHER_API_HOST: injected -> ${_qwx_host}")
else()
    message(STATUS "QWEATHER_API_HOST: not set, using source default")
endif()

if(NOT _qwx_loc STREQUAL "")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        "QWEATHER_LOC_ID=\"${_qwx_loc}\"")
    message(STATUS "QWEATHER_LOC_ID: injected -> ${_qwx_loc}")
endif()

# =============================================================================
#  ★ §73.28（S8）music_source 云端音源配置注入 —— 与 QWEATHER 同一纪律：
#    token 绝不写进 git 跟踪源码，只从环境变量注入（tools/idf_env.local.ps1 提供，
#    已被 .gitignore 忽略）。未注入时 music_source.c 的 #ifndef 占位为空串，
#    行为 = "云音源未配置"（打印 not configured 并跳过云搜索）。
# =============================================================================

set(_music_base "$ENV{MUSIC_BASE_URL}")
set(_music_token "$ENV{MUSIC_TOKEN}")

if(NOT _music_base STREQUAL "")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        "MUSIC_BASE_URL_DEFAULT=\"${_music_base}\"")
    message(STATUS "MUSIC_BASE_URL: injected (value hidden)")
else()
    message(STATUS "MUSIC_BASE_URL: not set, cloud music disabled")
endif()

if(NOT _music_token STREQUAL "")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        "MUSIC_TOKEN_DEFAULT=\"${_music_token}\"")
    string(LENGTH "${_music_token}" _music_token_len)
    message(STATUS "MUSIC_TOKEN: injected (len=${_music_token_len}, value hidden)")
else()
    message(STATUS "MUSIC_TOKEN: not set, cloud music disabled")
endif()

# =============================================================================
#  网关地址注入（可选）—— 服务器地址同样不进被跟踪源码
#    $ENV{PET_GATEWAY_URL} → -DPET_GATEWAY_URL_DEFAULT="ws://…"
#  未注入时：ws_client.c 的 #ifndef 占位为空串，地址只从网页管理端来
#            （NVS pet_cfg/ws_base）；ws_client_start() 会在没配时直接返回并打一条日志。
# =============================================================================
set(_gw_url "$ENV{PET_GATEWAY_URL}")
if(NOT _gw_url STREQUAL "")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        "PET_GATEWAY_URL_DEFAULT=\"${_gw_url}\"")
    message(STATUS "PET_GATEWAY_URL: injected (value hidden)")
else()
    message(STATUS "PET_GATEWAY_URL: not set, gateway address comes from NVS (web UI)")
endif()
