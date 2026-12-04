# sink shell integration for bash.
#
# Tells sink what the shell knows and the screen doesn't say, in escape
# sequences only sink acts on -- other terminals ignore them:
#
#   OSC 133;A   a prompt starts here: prompt jumps (Cmd+Up/Down)
#   OSC 133;B   the command line starts here: mouse editing
#   OSC 133;C   the command is running: that line is finished (bash 4.4+)
#   OSC 7       the current directory: new tabs and splits start there
#
# Nothing here changes how the shell behaves. To turn it off, put
#   shell_integration = false
# at the top of ~/.config/sink/sink.toml.
#
# How it gets loaded: it doesn't touch startup at all. bash starts exactly as
# it would anywhere else -- a normal login shell reading your startup files in
# its normal order. sink only puts a loader in PROMPT_COMMAND in bash's
# environment, so this file is read just before the first prompt, after all
# of those files have run. If they replace PROMPT_COMMAND outright, it never
# loads, and the shell simply runs without integration.

_sink_status=$?
if [[ -n ${_sink_integration-} || $- != *i* ]]; then return $_sink_status; fi
_sink_integration=1

# The loader has done its job. Swap it for ':' so the commands around it still
# parse, and stop handing PROMPT_COMMAND and the loader's path down to other
# shells started from this one.
_sink_loader='builtin source "$SINK_BASH_INTEGRATION"'
if [[ "$(builtin declare -p PROMPT_COMMAND 2>/dev/null)" == "declare -a"* ]]; then
    for _sink_i in "${!PROMPT_COMMAND[@]}"; do
        PROMPT_COMMAND[_sink_i]=${PROMPT_COMMAND[_sink_i]//"$_sink_loader"/:}
    done
    PROMPT_COMMAND+=(_sink_prompt_command)
else
    PROMPT_COMMAND=${PROMPT_COMMAND//"$_sink_loader"/:}
    PROMPT_COMMAND="$PROMPT_COMMAND"$'\n'_sink_prompt_command
fi
builtin export -n PROMPT_COMMAND
builtin unset SINK_BASH_INTEGRATION _sink_loader _sink_i

# A at the start of the prompt, B at its end -- where the command line
# begins. Inside \[ \] so readline knows they take no columns.
_sink_mark_a='\[\e]133;A\a\]'
_sink_mark_b='\[\e]133;B\a\]'

# file://host/path, with the path percent-encoded byte by byte. Inside WSL,
# sink runs on Windows, so the path is one Windows can open: /mnt/c/... is
# C:/..., and the distro's own files are \\wsl.localhost\<distro>\...
_sink_report_cwd() {
    local LC_ALL=C path="$PWD" host="$HOSTNAME" encoded='' c i
    if [[ -n ${WSL_DISTRO_NAME-} ]]; then
        if [[ $path == /mnt/[a-zA-Z] || $path == /mnt/[a-zA-Z]/* ]]; then
            c=${path:6}; host='' path="/${path:5:1}:${c:-/}"
        else
            host='wsl.localhost' path="/$WSL_DISTRO_NAME$path"
        fi
    fi
    for (( i = 0; i < ${#path}; i++ )); do
        c=${path:i:1}
        case $c in
            [A-Za-z0-9/._~-]) encoded+=$c ;;
            *) builtin printf -v c '%%%02X' "'$c"; encoded+=$c ;;
        esac
    done
    builtin printf '\e]7;file://%s%s\a' "$host" "$encoded"
}

# Last among the prompt commands from the second prompt on (it was appended
# after everything your startup files put there), so the marks go onto PS1
# after anything that rebuilds it.
_sink_prompt_command() {
    local ret=$?
    _sink_report_cwd
    PS1=${PS1//"$_sink_mark_a"/}
    PS1=${PS1//"$_sink_mark_b"/}
    PS1="$_sink_mark_a$PS1$_sink_mark_b"
    return $ret
}

# PS0 is printed once a command has been read, just before it runs.
if (( BASH_VERSINFO[0] > 4 || (BASH_VERSINFO[0] == 4 && BASH_VERSINFO[1] >= 4) )); then
    PS0="${PS0-}"'\e]133;C\a'
fi

# Inside WSL, Linux runs Windows programs only by their full names, so sink's
# commands are sinkview.exe and so on; these give them their own. A picture's
# Linux path goes to sinkview as the Windows path it can open. Its output goes
# through cat: written to the console from Windows, the picture's escape
# sequence came out as text. That leaves sinkview no console to ask the cell
# size of, so it's asked here (CSI 16 t) and passed on in SINK_VIEW_CELL.
if [[ -n ${WSL_DISTRO_NAME-} ]] && builtin command -v sinkview.exe >/dev/null 2>&1; then
    sinkview() {
        local a cell= reply= old s
        local -a args
        args=()
        for a in "$@"; do
            if [[ -e $a ]]; then args+=("$(wslpath -w "$a")"); else args+=("$a"); fi
        done
        if old=$(stty -g </dev/tty 2>/dev/null); then
            stty raw -echo min 0 time 3 </dev/tty
            printf '\033[16t' >/dev/tty
            reply=$(dd bs=64 count=1 </dev/tty 2>/dev/null)
            stty "$old" </dev/tty
            if [[ $reply == *'[6;'*t* ]]; then
                s=${reply#*\[6;}; s=${s%%t*}
                cell="${s#*;},${s%%;*}"
            fi
        fi
        SINK_VIEW_CELL=$cell WSLENV="${WSLENV:+$WSLENV:}SINK_VIEW_CELL" sinkview.exe "${args[@]}" | cat
    }
    sinkdemo() { sinkdemo.exe "$@"; }
    sinksing() { sinksing.exe "$@"; }
fi

# This first prompt: the appended command only runs from the next one.
_sink_prompt_command
return $_sink_status
