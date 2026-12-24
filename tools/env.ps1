# Dot-source before any build or test command of this checkout on Windows:  . tools\env.ps1
# Points the temp folders and the caches into this checkout's scratch\, so nothing lands in %TEMP% or the
# profile. Build trees go to scratch\build\<name> (README); ctest gives every test its own folder under scratch\t.
$kt_s = Join-Path (Split-Path -Parent $PSScriptRoot) 'scratch'
$env:TMP = Join-Path $kt_s 'tmp'; $env:TEMP = $env:TMP; $env:TMPDIR = $env:TMP
$env:CCACHE_DIR = Join-Path $kt_s 'ccache'
$env:PYTHONPYCACHEPREFIX = Join-Path $kt_s 'pycache'
New-Item -ItemType Directory -Force -Path $env:TMP | Out-Null
Remove-Variable kt_s
