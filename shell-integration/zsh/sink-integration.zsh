# sink shell integration for zsh.
#
# Loaded by the .zshenv beside this file, which sink has zsh read first. It
# tells sink what the shell knows and the screen doesn't say, in escape
# sequences only sink acts on -- other terminals ignore them:
#
#   OSC 133;A      a prompt starts here: prompt jumps (Cmd+Up/Down)
#   OSC 133;B      the command line starts here: mouse editing
#   OSC 133;C      the command is running: that line is finished
#   OSC 7          the current directory: new tabs and splits start there
#   OSC 6973;L=n   the command line is n characters long, so a click past its
#                  end can't step into text that isn't part of it -- an
#                  autosuggestion, which a step to the right would accept
#
# Nothing here changes how the shell behaves, but for one key: Delete, if
# nothing has bound it, deletes the character under the cursor (below). To
# turn it off, put
#   shell_integration = false
# at the top of ~/.config/sink/sink.toml.

# Once per shell.
[[ -n ${_sink_integration-} ]] && return
typeset -g _sink_integration=1

builtin autoload -Uz add-zsh-hook

# The hooks go in at the first prompt rather than now. This file runs before
# your .zshrc, and that is where themes and frameworks install their hooks;
# going in after them is what lets the prompt marks survive a theme.
_sink_first_prompt() {
    local ret=$?
    add-zsh-hook -d precmd _sink_first_prompt
    add-zsh-hook precmd _sink_precmd
    add-zsh-hook preexec _sink_preexec
    builtin autoload -Uz is-at-least
    if is-at-least 5.3; then
        builtin autoload -Uz add-zle-hook-widget
        add-zle-hook-widget line-init _sink_line_init
        add-zle-hook-widget line-pre-redraw _sink_line_pre_redraw
    fi
    # Deleting a selection with the mouse sends Delete (ESC [3~) for each
    # character. macOS's /etc/zshrc binds it, as do zsh's frameworks; a bare
    # zsh on Linux doesn't, and types a ~ for it instead. Bound here only if
    # it's still unbound after your .zshrc, so a binding of yours stands.
    if [[ $(builtin bindkey -M main '^[[3~' 2>/dev/null) == *' undefined-key' ]]; then
        builtin bindkey -M main '^[[3~' delete-char
    fi
    _sink_precmd
    return ret
}
add-zsh-hook precmd _sink_first_prompt

_sink_precmd() {
    local ret=$?
    local percent=0
    [[ -o prompt_percent ]] && percent=1
    builtin emulate -L zsh

    # Last in line from here on, so a theme that rebuilds PS1 in its own
    # hook has done it by the time the marks go on.
    if [[ ${precmd_functions[-1]-} != _sink_precmd ]]; then
        precmd_functions=(${precmd_functions:#_sink_precmd} _sink_precmd)
    fi

    _sink_report_cwd

    # A at the start of the prompt, B at its end -- the end being where the
    # command line begins. Inside %{ %} so zsh knows they take no columns.
    # Stripped first, so a PS1 that is not rebuilt doesn't collect copies.
    if (( percent )); then
        local a=$'%{\e]133;A\a%}' b=$'%{\e]133;B\a%}'
        PS1=${PS1//${(b)a}/}
        PS1=${PS1//${(b)b}/}
        PS1=$a$PS1$b
    fi
    return ret
}

_sink_preexec() {
    builtin print -rn -- $'\e]133;C\a'
}

# The command line has begun, with the prompt drawn. B is already in PS1
# whenever _sink_precmd ran last; at the very first prompt a theme can rebuild
# PS1 after it, so the marks are sent from here too -- A only if PS1 has lost
# it, since A belongs at the prompt's first row and this is its last.
_sink_line_init() {
    if [[ $PS1 != *$'\e]133;A\a'* ]]; then
        builtin print -rn -- $'\e]133;A\a'
    fi
    builtin print -rn -- $'\e]133;B\a'
}

_sink_line_pre_redraw() {
    builtin print -rn -- $'\e]6973;L='"${#BUFFER}"$'\a'
}

# file://host/path, with the path percent-encoded byte by byte. Inside WSL,
# sink runs on Windows, so the path is one Windows can open: /mnt/c/... is
# C:/..., and the distro's own files are \\wsl.localhost\<distro>\...
_sink_report_cwd() {
    builtin emulate -L zsh
    builtin setopt extended_glob no_multibyte
    local dir=$PWD host=$HOST
    if [[ -n ${WSL_DISTRO_NAME-} ]]; then
        if [[ $dir == /mnt/[a-zA-Z] || $dir == /mnt/[a-zA-Z]/* ]]; then
            local rest=${dir[7,-1]}; host='' dir="/${dir[6]}:${rest:-/}"
        else
            host='wsl.localhost' dir="/$WSL_DISTRO_NAME$dir"
        fi
    fi
    local encoded=${dir//(#m)[^A-Za-z0-9\/._~-]/%${(l:2::0:)$(( [##16] #MATCH ))}}
    builtin print -rn -- $'\e]7;file://'"${host}${encoded}"$'\a'
}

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
