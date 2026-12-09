$ErrorActionPreference = 'Continue'
Set-Location 'C:\Users\xiao1\Desktop\esp32\pet_companion'
. 'C:\Espressif\tools\Microsoft.v6.1.PowerShell_profile.ps1'
# 私密配置（和风天气 key/host/loc、云端网关、音乐 token）只在 configure 阶段注入；
# 之前漏了这一步，固件退化成空 host/loc → 天气接口 URL 解析失败。
. 'C:\Users\xiao1\Desktop\esp32\pet_companion\tools\idf_env.local.ps1'
idf.py reconfigure *> build_detached.log
idf.py build *>> build_detached.log
"EXIT=$LASTEXITCODE" | Out-File -Append build_detached.log
