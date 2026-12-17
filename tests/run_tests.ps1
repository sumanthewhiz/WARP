<#
.SYNOPSIS
  Runs WARP's Python tests (wrapper around tests/run_tests.py).

.EXAMPLE
  .\tests\run_tests.ps1               # every deterministic test
  .\tests\run_tests.ps1 -Layer l3     # evaluation layer only
  .\tests\run_tests.ps1 -List
#>
[CmdletBinding()]
param(
    [ValidateSet('l1', 'l3')]
    [string]$Layer,
    [switch]$List,
    [Parameter(ValueFromRemainingArguments = $true)]
    [string[]]$PytestArgs
)

$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$python = (Get-Command python -ErrorAction Stop).Source
& $python -m pip install --quiet --disable-pip-version-check -r (Join-Path $here 'requirements.txt')
if ($LASTEXITCODE -ne 0) { Write-Error 'Failed to install the test requirements'; exit $LASTEXITCODE }
$arguments = @((Join-Path $here 'run_tests.py'))
if ($Layer) { $arguments += @('--layer', $Layer) }
if ($List) { $arguments += '--list' }
if ($PytestArgs) { $arguments += $PytestArgs }
& $python @arguments
exit $LASTEXITCODE
