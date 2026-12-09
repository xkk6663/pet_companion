import io
t = io.open('serial_live.txt', 'rb').read().decode('utf-8', 'ignore').splitlines()
keys = ('MINIAPP_RT', 'MIC_GATE', 'audio_service', 'BOOT_GUARD', 'boot done', 'got ip', 'assert', 'abort', 'failed', 'page created')
sel = [l for l in t if any(k in l for k in keys)]
io.open('boot_check2.txt', 'w', encoding='utf-8').write('\n'.join(sel[-40:]))
print('lines', len(t), 'sel', len(sel))
