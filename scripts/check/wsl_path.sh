# Source this, do not run it: `. scripts/check/wsl_path.sh`.
#
# Under WSL, PATH also holds the Windows PATH (/mnt/c/...). Every link runs
# `cc`, which looks for its linker in every PATH entry, and each lookup in a
# Windows directory crosses into the Windows file system: about 0.2s a link,
# against 0.01s without them (measured with 51 such entries). The suite links
# more than a thousand programs. This drops those entries for the calling
# script and its children only; anywhere but WSL it changes nothing.
if [ -n "${WSL_DISTRO_NAME:-}" ]; then
    _turf_path=""
    _turf_ifs="$IFS"
    IFS=:
    for _turf_dir in $PATH; do
        case "$_turf_dir" in
            /mnt/[a-zA-Z] | /mnt/[a-zA-Z]/*) ;;
            *) _turf_path="${_turf_path:+$_turf_path:}$_turf_dir" ;;
        esac
    done
    IFS="$_turf_ifs"
    PATH="$_turf_path"
    export PATH
    unset _turf_path _turf_ifs _turf_dir
fi
