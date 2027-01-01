#!/system/bin/sh
# SPDX-License-Identifier: MIT
# Session timer: how long the goggles have been on, or how long since "Start again". docs/MODS.md, section 5, explains the
# files used here. It writes only to RAM, and only when the text has changed.

# Seconds since power-on, in $up. Not from the clock: that one starts wrong and is set later. A new process knows when it
# was started, counted from power-on: number 22 of its stat line, in hundredths of a second. Without it: count the rounds.
up=0
now() {
    set -- $(cat /proc/self/stat 2>/dev/null)
    case ${22:-} in
        ''|0|*[!0-9]*) up=$((up + 1)) ;;
        *) up=$((${22} / 100)) ;;
    esac
}

# Writes $2 to $HALO_MOD_RUN.$1: a new file and a rename, so that nobody reads half of it
put() { printf '%s\n' "$2" > "$HALO_MOD_RUN.$1.new" && mv "$HALO_MOD_RUN.$1.new" "$HALO_MOD_RUN.$1"; }

echo "started on HaloOS $HALO_VERSION ($HALO_MODEL)"
zero=0; last=0; text=; status=
while :; do
    now

    # the pilot's settings: read line by line, never run as code
    seconds=on; format=h:mm
    if [ -f "$HALO_MOD_RUN.settings" ]; then
        while IFS='=' read -r key value; do
            case $key in
                seconds) seconds=$value ;;
                format) format=$value ;;
            esac
        done < "$HALO_MOD_RUN.settings"
    fi

    # new taps: the numbers go up, so each one counts once
    if [ -f "$HALO_MOD_RUN.action" ]; then
        while read -r num key; do
            case $num in ''|*[!0-9]*) continue ;; esac
            [ "$num" -gt "$last" ] || continue
            last=$num
            if [ "$key" = reset ]; then zero=$up; echo "set to zero"; fi
        done < "$HALO_MOD_RUN.action"
    fi

    t=$((up - zero)); h=$((t / 3600)); m=$((t / 60)); s=$((t % 60))
    case $format,$seconds in
        Minutes,on) new=$(printf 'fg|%d:%02d' "$m" "$s") ;;
        Minutes,*)  new="fg|$m min" ;;
        *,on)       new=$(printf 'fg|%d:%02d:%02d' "$h" $((m % 60)) "$s") ;;
        *)          new=$(printf 'fg|%d:%02d' "$h" $((m % 60))) ;;
    esac
    [ "$new" = "$text" ] || { put text "$new" && text=$new; }
    new="time=$h h $((m % 60)) min"
    [ "$new" = "$status" ] || { put status "$new" && status=$new; }
    sleep 1
done
