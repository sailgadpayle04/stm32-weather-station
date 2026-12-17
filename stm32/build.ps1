# Build the weather firmware; add -Flash to write it to the Nucleo.
param([switch]$Flash, [string[]]$Define = @())
$ErrorActionPreference = 'Stop'
$plugins = 'C:\ST\STM32CubeIDE_*\STM32CubeIDE\plugins'
$gcc = (Resolve-Path "$plugins\*gnu-tools-for-stm32*\tools\bin\arm-none-eabi-gcc.exe" | Select-Object -Last 1).Path
$cli = (Resolve-Path "$plugins\*cubeprogrammer*\tools\bin\STM32_Programmer_CLI.exe" | Select-Object -Last 1).Path
$elf = "$PSScriptRoot\weather.elf"
if (-not (Test-Path "$PSScriptRoot\font.h")) { & "$PSScriptRoot\font.ps1" }
& $gcc -mcpu=cortex-m4 -mthumb -Os -Wall -Wextra -nostartfiles --specs=nano.specs @($Define | ForEach-Object { "-D$_" }) -T "$PSScriptRoot\f446re.ld" "$PSScriptRoot\main.c" -o $elf
if ($LASTEXITCODE) { throw 'Build failed' }
"Built $elf"
if ($Flash) {
    & $cli -c port=SWD mode=UR -w $elf -v -rst
    if ($LASTEXITCODE) { throw 'Flash failed' }
}
