#!/vendor/bin/sh
# Route 6.18 module loads to the isolated 6.18 tree. Keep 4.19 unchanged.
read -r linux label release rest < /proc/version || exit 1
case "$release" in
    6.18.*) ;;
    *)
        case "${1:-}" in
            --load-early|--load-late) exit 0 ;;
        esac
        exec /vendor/bin/modprobe "$@"
        ;;
esac

moddir=/vendor_dlkm/lib/modules/6.18

is_loaded() {
    mname=${1//-/_}
    /vendor/bin/grep -q "^${mname} " /proc/modules 2>/dev/null
}

load_one() {
    mod="$1"
    name=${mod%.ko}
    is_loaded "$name" && return 0
    if /vendor/bin/modprobe -d "$moddir" "$name" >/dev/null 2>&1; then
        return 0
    fi
    # Fall back to direct insmod for modules not yet listed in modules.dep.
    /vendor/bin/insmod "$moddir/${name}.ko" 2>/dev/null
}

load_all() {
    list=""
    if [ -f "$moddir/modules.load" ]; then
        while read -r line; do
            case "$line" in ''|'#'*) continue ;; esac
            list="$list $line"
        done < "$moddir/modules.load"
    fi
    if [ -z "$list" ]; then
        for path in "$moddir"/*.ko; do
            [ -f "$path" ] || continue
            name=${path##*/}
            list="$list $name"
        done
    fi
    [ -n "$list" ] || exit 0
    rc=0
    for mod in $list; do
        load_one "$mod" || rc=1
    done
    exit "$rc"
}

case "${1:-}" in
    --load-early|--load-late)
        shift
        if [ "$#" -gt 0 ]; then
            rc=0
            for m in "$@"; do
                load_one "$m" || rc=1
            done
            exit "$rc"
        fi
        load_all
        ;;
    *)
        # Stock 4.19 module names must never fall through to the flat tree.
        exit 0
        ;;
esac
