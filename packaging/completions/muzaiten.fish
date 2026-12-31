# fish completion for muzaiten
function __muzaiten_words
    set -l words (commandline -opc)
    set -l program $words[1]
    set -l command
    set -e words[1]
    while set -q words[1]
        switch $words[1]
            case --state-root --data-dir --state-dir --cache-dir --config-dir
                set -e words[1]
            case '-*'
            case '*'
                set -a command $words[1]
        end
        set -e words[1]
    end
    switch (count $command)
        case 0
            $program help --words 2>/dev/null | string replace -r ' .*' ''
        case 1
            $program help --words 2>/dev/null | string match -r "^$command .*" | string split ' ' | tail -n +2
    end
end
complete -c muzaiten -n 'test (count (__muzaiten_words)) -gt 0' -f -a '(__muzaiten_words)'
