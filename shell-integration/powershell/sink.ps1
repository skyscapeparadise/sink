# sink shell integration for PowerShell (Windows PowerShell 5.1 and
# PowerShell 7).
#
# Tells sink what the shell knows and the screen doesn't say, in escape
# sequences only sink acts on -- other terminals ignore them:
#
#   OSC 133;A   a prompt starts here: prompt jumps (Ctrl+Shift+Up/Down)
#   OSC 133;B   the command line starts here: mouse editing
#   OSC 133;C   the command is running: that line is finished
#   OSC 7       the current directory: new tabs and splits start there
#
# Apart from the console's encoding on Windows PowerShell 5.1 (below),
# nothing here changes how the shell behaves. To turn it off, put
#   shell_integration = false
# at the top of %APPDATA%\sink\sink.toml.
#
# How it gets loaded: sink starts PowerShell with -NoExit and this file's text
# as its command (-EncodedCommand). PowerShell runs that after your profile, so
# your profile loads exactly as it would anywhere else; and since it isn't a
# script file, it runs whatever the execution policy.

if (Get-Variable -Name __sink_integration -Scope Global -ErrorAction Ignore) { return }
$global:__sink_integration = $true

# The one thing changed: Windows PowerShell 5.1 draws the line you type in the
# console's old code page (437 for English Windows), so anything outside it --
# Chinese, Japanese, emoji -- shows as ? while you type. UTF-8 draws it, and
# reads the output of programs that write UTF-8 (git, node) correctly too.
# PowerShell 7 is left as it is.
if ($PSVersionTable.PSVersion.Major -lt 6) {
    [Console]::OutputEncoding = [System.Text.UTF8Encoding]::new($false)
}

# Your prompt, whatever drew it (a theme included), with the marks round it.
# Your prompt runs first, so it sees $? as the last command left it.
$global:__sink_prompt = $function:prompt
function global:prompt {
    $text = & $global:__sink_prompt
    $e = [char]27
    $bel = [char]7
    $cwd = ''
    $location = $ExecutionContext.SessionState.Path.CurrentLocation
    if ($location.Provider.Name -eq 'FileSystem') {
        # file:///C:/Users/..., percent-encoded.
        $cwd = "$e]7;" + ([System.Uri]$location.ProviderPath).AbsoluteUri + $bel
    }
    "$cwd$e]133;A$bel$text$e]133;B$bel"
}

# C when Enter accepts the line -- unless your profile has put something else
# on Enter, which is left alone.
if (Get-Module PSReadLine) {
    $enter = Get-PSReadLineKeyHandler -Bound | Where-Object { $_.Key -eq 'Enter' } | Select-Object -First 1
    if ($enter -and $enter.Function -eq 'AcceptLine') {
        Set-PSReadLineKeyHandler -Key Enter -ScriptBlock {
            [Microsoft.PowerShell.PSConsoleReadLine]::AcceptLine()
            [Console]::Write("$([char]27)]133;C$([char]7)")
        }
    }
    Remove-Variable enter
}
