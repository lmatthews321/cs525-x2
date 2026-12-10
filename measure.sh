#!/usr/bin/env bash

TARGETS=(
    "Boise State|www.boisestate.edu"
    "CDN|example.com"
    "Utah|mirrors.xmission.com"
    "California|mirrors.ocf.berkeley.edu"
    "New York|mirrors.rit.edu"
    "Germany|ftp.fau.de"
    "Japan|ftp.jaist.ac.jp"
    "Bad certificate: expired|expired.badssl.com"
    "Bad certificate: wrong host|wrong.host.badssl.com"
    "Bad certificate: self-signed|self-signed.badssl.com"
    "Bad certificate: untrusted root|untrusted-root.badssl.com"
    "Bad certificate: revoked|revoked.badssl.com"
)

if [[ $# -ne 1 ]]; then
    printf 'Usage: %s {laptop|onyx|codespace}\n' "$0" >&2
    exit 1
fi

VANTAGE=$1
case "$VANTAGE" in
    laptop|onyx|codespace) ;;
    *)
        printf 'Usage: %s {laptop|onyx|codespace}\n' "$0" >&2
        exit 1
        return
esac

exec > >(tee "measurements-$VANTAGE.txt") 2>&1
SECONDS=0

if make; then
    :
else
    build_status=$?
    printf 'Build failed with exit status %d; stopping without measurements.\n' "$build_status"
    exit "$build_status"
fi

header_command() {
    local name=$1
    shift
    printf '\n--- %s ---\n' "$name"
    if command -v "$1" >/dev/null 2>&1; then
        "$@"
    else
        printf '%s is not available.\n' "$1"
    fi
}

print_macos_ipv4_prefixes() {
    if ! command -v ifconfig >/dev/null 2>&1; then
        printf 'ifconfig is not available.\n'
        return
    fi
    while IFS= read -r line; do
        case "$line" in
            [![:space:]]*:*)
                interface=${line%%:*}
                ;;
            *" inet "*)
                set -- $line
                address=$2
                mask=
                for ((field = 1; field <= $#; field++)); do
                    if [[ ${!field} == netmask ]]; then
                        next_field=$((field + 1))
                        mask=${!next_field}
                        break
                    fi
                done
                if [[ $mask == 0x* ]]; then
                    mask_value=$((16#${mask#0x}))
                    prefix=0
                    for ((bit = 31; bit >= 0; bit--)); do
                        if (( (mask_value >> bit) & 1 )); then
                            prefix=$((prefix + 1))
                        fi
                    done
                    printf '%s: inet %s/%d\n' "$interface" "$address" "$prefix"
                else
                    printf '%s: inet %s netmask %s\n' "$interface" "$address" "$mask"
                fi
                ;;
        esac
    done < <(ifconfig -a)
}

print_laptop_link() {
    printf '\n--- Laptop link details ---\n'
    case "$(uname -s)" in
        Darwin)
            header_command 'Wi-Fi (802.11 mode, band, channel, width, signal, noise, transmit rate)' system_profiler SPAirPortDataType
            header_command 'Ethernet link speed and duplex' system_profiler SPNetworkDataType
            ;;
        Linux)
            if [[ -n ${WSL_INTEROP:-} ]] || grep -qiE '(microsoft|wsl)' /proc/sys/kernel/osrelease 2>/dev/null; then
                printf 'WSL host Wi-Fi details:\n'
                if command -v netsh.exe >/dev/null 2>&1; then
                    netsh.exe wlan show interfaces
                    printf 'Windows netsh reports radio type, channel, signal, and rates when available; it does not report band/frequency, channel width, or noise.\n'
                else
                    printf 'netsh.exe is not available through WSL interop; run "netsh wlan show interfaces" in Windows to inspect the host Wi-Fi connection.\n'
                fi
                return
            fi
            if command -v iw >/dev/null 2>&1; then
                wifi_interfaces=$(iw dev 2>/dev/null | awk '$1 == "Interface" { print $2 }')
            else
                wifi_interfaces=
            fi
            wifi_found=0
            for interface in $wifi_interfaces; do
                link_info=$(iw dev "$interface" link 2>&1)
                if [[ $link_info == *"Connected to"* ]]; then
                    wifi_found=1
                    printf '\nWi-Fi interface: %s\n' "$interface"
                    printf '%s\n' "$link_info"
                    case "$link_info" in
                        *EHT-MCS*) standard='802.11be' ;;
                        *HE-MCS*) standard='802.11ax' ;;
                        *VHT-MCS*) standard='802.11ac' ;;
                        *HT-MCS*) standard='802.11n' ;;
                        *) standard='not reported by iw' ;;
                    esac
                    printf 'Negotiated 802.11 standard: %s\n' "$standard"
                    channel_info=$(iw dev "$interface" info 2>&1)
                    printf '%s\n' "$channel_info"
                    frequency=$(printf '%s\n' "$channel_info" |
                        sed -nE 's/.*\(([0-9]+) MHz\).*/\1/p' | head -n 1)
                    if [[ $frequency =~ ^[0-9]+$ ]]; then
                        if (( frequency >= 2400 && frequency < 2500 )); then
                            band='2.4 GHz'
                        elif (( frequency >= 4900 && frequency < 5925 )); then
                            band='5 GHz'
                        elif (( frequency >= 5925 && frequency < 7125 )); then
                            band='6 GHz'
                        else
                            band='unknown'
                        fi
                        printf 'Band: %s\n' "$band"
                    fi
                    iw dev "$interface" survey dump 2>&1
                    printf 'Supported 802.11 PHY capabilities:\n'
                    iw phy 2>&1 | grep -E 'Wiphy|Band |MHz|HT Capabilities|VHT Capabilities|HE Iftypes|EHT Iftypes' || :
                fi
            done
            if (( wifi_found == 0 )); then
                interface=$(ip route show default 2>/dev/null | awk 'NR == 1 { for (i = 1; i <= NF; i++) if ($i == "dev") print $(i + 1) }')
                if [[ -n $interface ]]; then
                    if [[ -d /sys/class/net/$interface/wireless ]]; then
                        printf 'Wi-Fi interface: %s\n' "$interface"
                        printf 'iw is not available; Wi-Fi mode, band, channel, width, signal, noise, and transmit rate cannot be queried.\n'
                    elif command -v ethtool >/dev/null 2>&1; then
                        printf 'Wired/default-route interface: %s\n' "$interface"
                        ethtool "$interface" 2>&1
                    elif [[ -r /sys/class/net/$interface/speed && -r /sys/class/net/$interface/duplex ]]; then
                        printf 'Wired/default-route interface: %s\n' "$interface"
                        printf 'Speed: %s Mb/s\nDuplex: %s\n' \
                            "$(cat "/sys/class/net/$interface/speed")" \
                            "$(cat "/sys/class/net/$interface/duplex")"
                    else
                        printf 'Wired/default-route interface: %s\n' "$interface"
                        printf 'Neither ethtool nor readable interface speed/duplex data is available.\n'
                    fi
                else
                    printf 'Could not determine the active network interface.\n'
                fi
            fi
            ;;
        *)
            printf 'No laptop link-detail commands are configured for this operating system.\n'
            ;;
    esac
}

section() {
    printf '\n=== %s ===\n' "$1"
    printf 'Started: '
    date -u '+%Y-%m-%dT%H:%M:%SZ'
}

printf 'Vantage point: %s\n' "$VANTAGE"
printf 'Header time (UTC): '
date -u
header_command 'Hostname' hostname
header_command 'uname -a' uname -a
printf '\n--- Git commit ---\n'
if git rev-parse --short HEAD; then
    :
else
    printf 'Short commit unavailable.\n'
fi
header_command 'OpenSSL version' openssl version
header_command 'curl --version' curl --version
printf '\n--- IPv4 addresses and prefixes ---\n'
if command -v ip >/dev/null 2>&1; then
    ip -4 addr
else
    print_macos_ipv4_prefixes
fi
printf '\n--- Default route ---\n'
if command -v ip >/dev/null 2>&1; then
    ip route
elif command -v route >/dev/null 2>&1; then
    route -n get default
else
    printf 'Neither ip nor route is available.\n'
fi
printf '\n--- Neighbor table ---\n'
if command -v ip >/dev/null 2>&1; then
    ip neigh
elif command -v arp >/dev/null 2>&1; then
    arp -an
else
    printf 'Neither ip nor arp is available.\n'
fi
if [[ $VANTAGE == laptop ]]; then
    print_laptop_link
fi

section 'public address'
PUBLIC_URL='https://checkip.amazonaws.com/'
printf 'Request URL: %s\n' "$PUBLIC_URL"
PUBLIC_OUTPUT=$(curl -4 -fsS "$PUBLIC_URL")
PUBLIC_STATUS=$?
PUBLIC_IP=$(printf '%s' "$PUBLIC_OUTPUT" | tr -d '\r\n')
if [[ -n $PUBLIC_IP ]]; then
    printf 'Returned address: %s\n' "$PUBLIC_IP"
fi
printf 'curl exit status: %d\n' "$PUBLIC_STATUS"

SEEN_ASNS=' '
fetch_network_info() {
    local resource=$1
    local response asn_list asn asn_response status

    printf '\nRIPEstat network-info for %s:\n' "$resource"
    response=$(curl -4 -fsS --get --data-urlencode "resource=$resource" \
        'https://stat.ripe.net/data/network-info/data.json')
    status=$?
    if [[ -n $response ]]; then
        printf '%s\n' "$response"
    fi
    printf 'curl exit status: %d\n' "$status"
    [[ $status -eq 0 ]] || return

    if command -v jq >/dev/null 2>&1; then
        asn_list=$(printf '%s\n' "$response" | jq -r '.data.asns[]? | tostring | sub("^AS"; "")' 2>/dev/null | sort -u)
    else
        asn_list=$(printf '%s\n' "$response" | tr '\n' ' ' |
            sed -nE 's/.*"asns"[[:space:]]*:[[:space:]]*\[([^]]*)\].*/\1/p' |
            grep -oE '[0-9]+' | sort -u)
    fi

    for asn in $asn_list; do
        [[ $asn =~ ^[0-9]+$ ]] || continue
        if [[ $SEEN_ASNS != *" $asn "* ]]; then
            SEEN_ASNS+="$asn "
            printf '\nRIPEstat as-overview for AS%s:\n' "$asn"
            asn_response=$(curl -4 -fsS --get --data-urlencode "resource=AS$asn" \
                'https://stat.ripe.net/data/as-overview/data.json')
            status=$?
            if [[ -n $asn_response ]]; then
                printf '%s\n' "$asn_response"
            fi
            printf 'curl exit status: %d\n' "$status"
        fi
    done
}

section 'who owns it'
if [[ -n $PUBLIC_IP && $PUBLIC_STATUS -eq 0 ]]; then
    fetch_network_info "$PUBLIC_IP"
else
    printf 'Skipping public-address RIPEstat lookup because no address was returned.\n'
fi
for target in "${TARGETS[@]:0:7}"; do
    IFS='|' read -r name host <<< "$target"
    printf '\nResolve %s (%s) with tlscheck -4:\n' "$name" "$host"
    TLS_OUTPUT=$(./tlscheck -4 "$host" 2>&1)
    TLS_STATUS=$?
    if [[ -n $TLS_OUTPUT ]]; then
        printf '%s\n' "$TLS_OUTPUT"
    fi
    printf 'tlscheck exit status: %d\n' "$TLS_STATUS"
    TARGET_IP=$(printf '%s\n' "$TLS_OUTPUT" |
        sed -nE 's/.*DNS:.* -> ([0-9]+\.[0-9]+\.[0-9]+\.[0-9]+):[0-9]+$/\1/p' |
        head -n 1)
    if [[ -n $TARGET_IP ]]; then
        printf 'Target IPv4 address: %s\n' "$TARGET_IP"
        fetch_network_info "$TARGET_IP"
    else
        printf 'Could not extract an IPv4 address for %s; skipping its RIPEstat lookup.\n' "$host"
    fi
done

HANDSHAKE_FAILURES=0
for target in "${TARGETS[@]:0:7}"; do
    IFS='|' read -r name host <<< "$target"
    section "handshake $(printf '%s' "$name" | tr '[:upper:] ' '[:lower:]_')"
    if ./tlscheck -4 -n 5 "$host"; then
        status=0
    else
        status=$?
        HANDSHAKE_FAILURES=$((HANDSHAKE_FAILURES + 1))
    fi
    printf 'Exit status: %d\n' "$status"
done

for target in "${TARGETS[@]:7}"; do
    IFS='|' read -r name host <<< "$target"
    section "bad certificate $(printf '%s' "$host" | tr '[:upper:]' '[:lower:]')"
    if ./tlscheck -4 "$host"; then
        status=0
    else
        status=$?
    fi
    printf 'Exit status: %d\n' "$status"
    if [[ $status -eq 1 ]]; then
        printf 'Retrying once because tlscheck exited with status 1.\n'
        if ./tlscheck -4 "$host"; then
            status=0
        else
            status=$?
        fi
        printf 'Retry exit status: %d\n' "$status"
    fi
done

DOWNLOAD_FAILURES=0
download_target() {
    local name=$1
    local host=$2
    local url="https://$host/debian/dists/trixie/main/binary-amd64/Packages.gz"
    local failed=0
    local trial output status http_code

    for trial in 1 2; do
        section "download $(printf '%s' "$name" | tr '[:upper:] ' '[:lower:]_') trial $trial"
        output=$(curl -4 -L -sS -o /dev/null \
            -w 'time_namelookup=%{time_namelookup} time_connect=%{time_connect} time_appconnect=%{time_appconnect} time_starttransfer=%{time_starttransfer} time_total=%{time_total} tuple=%{local_ip}:%{local_port} -> %{remote_ip}:%{remote_port} http_status=%{http_code} bytes=%{size_download} speed_bytes_per_second=%{speed_download}\n' \
            "$url")
        status=$?
        if [[ -n $output ]]; then
            printf '%s\n' "$output"
        fi
        printf 'curl exit status: %d\n' "$status"
        http_code=$(printf '%s\n' "$output" | sed -nE 's/.*http_status=([0-9]{3}).*/\1/p' | head -n 1)
        if [[ $status -ne 0 || $http_code != 200 ]]; then
            failed=1
        fi
    done
    if (( failed )); then
        DOWNLOAD_FAILURES=$((DOWNLOAD_FAILURES + 1))
    fi
}

download_target Utah mirrors.xmission.com
download_target Japan ftp.jaist.ac.jp

for host in mirrors.xmission.com ftp.jaist.ac.jp; do
    section "route $(printf '%s' "$host" | tr '[:upper:]' '[:lower:]')"
    if command -v mtr >/dev/null 2>&1; then
        if mtr -n -z -T -P 443 -r -c 3 "$host"; then
            :
        else
            status=$?
            printf 'mtr exit status: %d; it may require privileges or the destination may be unreachable. Continuing.\n' "$status"
        fi
    else
        printf 'mtr is not installed on this vantage point; skipping this route measurement.\n'
    fi
done

section 'neighbors again'
if command -v ip >/dev/null 2>&1; then
    ip neigh
elif command -v arp >/dev/null 2>&1; then
    arp -an
else
    printf 'Neither ip nor arp is available.\n'
fi

printf '\nSummary: elapsed %d seconds; handshake targets failed: %d; download targets failed: %d.\n' \
    "$SECONDS" "$HANDSHAKE_FAILURES" "$DOWNLOAD_FAILURES"
