$ErrorActionPreference = 'Stop'
$kits = (Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows Kits\Installed Roots').KitsRoot10
$fxc = Get-ChildItem (Join-Path $kits 'bin') -Directory |
    Where-Object { $_.Name -match '^\d+(\.\d+){3}$' } |
    Sort-Object { [version]$_.Name } -Descending |
    ForEach-Object { Join-Path $_.FullName 'x64\fxc.exe' } |
    Where-Object { Test-Path -LiteralPath $_ } |
    Select-Object -First 1
if (!$fxc) { throw 'Windows SDK fxc.exe not found' }

$win32 = Join-Path $PSScriptRoot '..\platform\win32'
function Build-Shader($output, $profile, $entry = 'main', $source = "$PSScriptRoot\shader\$output.hlsl") {
    & $fxc /nologo /O3 /Qstrip_reflect /Qstrip_debug /T $profile /E $entry /Fo "$win32\$output.cso" $source
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

Write-Host "Using $fxc"
Build-Shader FrameGenerationWarp cs_5_0
Build-Shader FrameGenerationMotion cs_5_0 Motion "$PSScriptRoot\shader\FrameGenerationCompose.hlsl"
Build-Shader FrameGenerationCompose cs_5_0 Compose
Build-Shader FrameRenderVS vs_5_0 VS
Build-Shader FrameRenderPS ps_5_0 PS
Build-Shader QuadVertexShader vs_5_0 main "$win32\d3d-render-utils\QuadVertexShader.hlsl"
Build-Shader ColorCorrectionPixelShader ps_5_0
Build-Shader CompressAxisAlignedPixelShader ps_5_0
Build-Shader rgbtoyuv420Y ps_5_0 LumaPS "$PSScriptRoot\shader\rgbtoyuv420.hlsl"
Build-Shader rgbtoyuv420UV ps_5_0 ChromaPS "$PSScriptRoot\shader\rgbtoyuv420.hlsl"
Build-Shader rgbtoyuv420Stats ps_5_0 ChromaStatsPS "$PSScriptRoot\shader\rgbtoyuv420.hlsl"
Build-Shader rgbtoyuv420Refine ps_5_0 RefineChromaPS "$PSScriptRoot\shader\rgbtoyuv420.hlsl"
