$ErrorActionPreference = 'Stop'
Push-Location $PSScriptRoot
$old = $env:PYTHONPATH
try {
    if (!(Test-Path 'build/gui-tools/PyInstaller')) {
        python -m pip install --target build/gui-tools PyInstaller==6.22.3 pyserial==3.5
        if ($LASTEXITCODE) { throw 'pip failed' }
    }
    $env:PYTHONPATH = (Resolve-Path 'build/gui-tools').Path
    python -m PyInstaller --onefile --windowed --name BLMusicTuner --noconfirm --specpath build --workpath build/work --distpath . tuner.py
    if ($LASTEXITCODE) { throw 'Packaging failed' }
    $test = Start-Process -FilePath '.\BLMusicTuner.exe' -ArgumentList '--self-test' -Wait -PassThru
    if ($test.ExitCode) { throw 'Startup self-test failed' }
    Write-Host 'Startup self-test passed.'
} finally {
    $env:PYTHONPATH = $old
    Pop-Location
}
