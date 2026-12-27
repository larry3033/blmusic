$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot
. 'C:\Espressif\tools\Microsoft.v6.0.2.PowerShell_profile.ps1'
$root = "$PSScriptRoot\build_test32"
$env:IDF_PATH = "$root\sdk\esp-idf-v6.1.1"
$env:IDF_TOOLS_PATH = "$root\tools61"
$env:PYTHONPATH = "$env:IDF_TOOLS_PATH\py"
$env:PYTHONUTF8 = '1'
$bt = "$root\community\esp-idf\components\bt"
if ((git -C "$root\community" rev-parse HEAD) -ne '1e7edc0342b7279ce6786a27f333717125c5363c') { throw 'Expected community v1.0.5-idf6.1' }
python "$env:IDF_PATH\tools\idf.py" -B build_community -D "BLMUSIC_COMMUNITY_BT=$($bt.Replace('\','/'))" -D 'SDKCONFIG=sdkconfig.multi' -D 'SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.community' reconfigure build
exit $LASTEXITCODE
