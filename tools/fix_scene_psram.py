import io, re
p = r"C:\Users\xiao1\Desktop\esp32\pet_companion\main\middleware\miniapp\miniapp_screen.c"
s = io.open(p, encoding="utf-8").read()

s = s.replace("static mi_scene_t s_pend;\nstatic mi_scene_t s_vis;\nstatic mi_scene_t s_prev;",
"""/* 三个场景 ≈ 100KB，必须放 PSRAM：静态 .bss 会挤爆内部 DRAM，
 * 导致 esp_wifi_init 拿不到 rx buffer 直接 abort bootloop（实测）。 */
static mi_scene_t *s_pend;
static mi_scene_t *s_vis;
static mi_scene_t *s_prev;""")

s = s.replace("s_pend.", "s_pend->").replace("s_vis.", "s_vis->").replace("s_prev.", "s_prev->")

s = s.replace("""    if (s_mtx == NULL) {
        return false;
    }
    for (int i = 0; i < 2; i++) {""",
"""    if (s_mtx == NULL) {
        return false;
    }
    if (s_pend == NULL || s_vis == NULL || s_prev == NULL) {
        size_t sz = sizeof(mi_scene_t);
        if (!s_pend) s_pend = heap_caps_calloc(1, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_vis)  s_vis  = heap_caps_calloc(1, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_prev) s_prev = heap_caps_calloc(1, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_pend || !s_vis || !s_prev) {
            ESP_LOGE(TAG, "scene alloc failed (%u B x3)", (unsigned)sz);
            return false;
        }
        ESP_LOGI(TAG, "scenes in psram: %u B x3", (unsigned)sz);
    }
    for (int i = 0; i < 2; i++) {""")

s = s.replace("""    mi_scene_t tmp = s_vis;
    s_vis = s_pend;
    s_pend = tmp;""",
"""    mi_scene_t *tmp = s_vis;
    s_vis = s_pend;
    s_pend = tmp;""")

s = s.replace("s_prev = s_vis;", "*s_prev = *s_vis;")
io.open(p, "w", encoding="utf-8", newline="\n").write(s)
print("done", len(s))
