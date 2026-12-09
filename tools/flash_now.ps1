$ErrorActionPreference = 'Continue'
Set-Location 'C:\Users\xiao1\Desktop\esp32\pet_companion'
. 'C:\Espressif\tools\Microsoft.v6.1.PowerShell_profile.ps1'
Remove-Item -Force '.\flash_now.log' -ErrorAction SilentlyContinue
esptool --chip esp32s31 -p COM9 -b 921600 write-flash 0x20000 build\display_audio_photo.bin *> flash_now.log
"EXIT=$LASTEXITCODE" | Out-File -Append -Encoding utf8 flash_now.log
