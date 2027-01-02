#!/bin/sh
# Run in the signed-in desktop session. Only Apple UI handles credentials.
set -u

open_settings() {
    if /usr/bin/open -b com.apple.systempreferences \
        'x-apple.systempreferences:com.apple.systempreferences.AppleIDSettings'; then
        return 0
    fi
    echo '请在「系统设置」侧栏顶部选择「登录」。'
    /usr/bin/open -b com.apple.systempreferences
}

check_account_host() {
    # -q ignores user curl options. A HEAD response, including a 4xx at the
    # service root, can establish TLS reachability but says nothing about login.
    response=$(/usr/bin/curl -q --silent --head --output /dev/null \
        --connect-timeout 4 --max-time 8 --write-out '%{http_code} %header{date}' "https://$1/")
    rc=$?
    case $rc in
        0)  printf '%s  TLS 已连接，HTTP %s\n' "$1" "${response%% *}"
            if [ "$1" = account.apple.com ]; then
                remote=$(LC_ALL=C /bin/date -ju -f '%a, %d %b %Y %T GMT' "${response#* }" +%s 2>/dev/null) || return 0
                printf '本机时间相对 HTTPS 响应时间约 %+d 秒\n' "$(( $(/bin/date +%s) - remote ))"
            fi
            return 0 ;;
        5|6) problem='DNS 解析失败' ;;
        7) problem='无法连接' ;;
        28) problem='连接超时' ;;
        35) problem='TLS 握手失败' ;;
        60) problem='证书校验失败，请核对日期和时间' ;;
        *) problem="HTTPS 请求失败（curl $rc）" ;;
    esac
    printf '%s  %s\n' "$1" "$problem"
    return 1
}

# Use the system URL loading stack as well as curl. Only emit the response
# status or a public URL error number, never headers or a redirect target.
check_system_https() {
    result=$(/usr/bin/nscurl --head --ignore-location --max-time 8 --dump-header - \
        --output /dev/null "https://$1/" 2>&1 | LC_ALL=C /usr/bin/awk '
        /^HTTP\/[0-9.]+ [1-5][0-9][0-9]([[:space:]]|$)/ { code = substr($2,1,3) }
        match($0, /NSURLErrorDomain Code=-[0-9]+/) && RLENGTH <= 29 { error = substr($0, RSTART, RLENGTH) }
        END {
            if (error) print error
            else if (code) print code
        }')
    case $result in
        [1-5][0-9][0-9]) printf '%s  URLSession HTTP %s\n' "$1" "$result" ;;
        *) printf '%s  URLSession %s\n' "$1" "${result:-未确认响应}"
           return 1 ;;
    esac
}

check_service() {
    # The same label (in particular akd) can exist in both launchd domains.
    label=${1##*/}
    if printf '%s\n' "$disabled" | /usr/bin/awk -v key="\"$label\"" '
        $1 == key && $2 == "=>" && $3 ~ /^(disabled|true),?$/ { found=1 }
        END { exit !found }'; then
        printf '%s  launchd 已禁用\n' "$1"
        return 1
    fi
    pid=$({
        /bin/launchctl print "$1" 2>/dev/null || printf '\nSERVICE_UNAVAILABLE\n'
    } | /usr/bin/awk '
        /^SERVICE_UNAVAILABLE$/ { exit 1 }
        $1 == "pid" && $2 == "=" && $3 ~ /^[1-9][0-9]*$/ && !seen { print $3; seen=1 }
    ') || {
        printf '%s  未能确认注册\n' "$1"
        return 1
    }
    if [ -z "$pid" ]; then
        printf '%s  launchd 已注册，未观察到 PID\n' "$1"
        return
    fi
    # Darwin comm can retain the requested executable path after exec redirects
    # a launchd job. ucomm reports the short process name selected by the kernel.
    program=$(/bin/ps -p "$pid" -o ucomm= 2>/dev/null | /usr/bin/awk 'NR == 1 { print $1 }')
    case "$program" in
        unixnu-absentd|apfs_boot_util)
            printf '%s  launchd 已注册，平台占位进程\n' "$1"
            return 1 ;;
        "${label##*.}") printf '%s  launchd 已注册，进程在运行\n' "$1" ;;
        *) printf '%s  launchd 已注册，进程状态未知\n' "$1" ;;
    esac
}

check_domain() {
    domain=$1
    shift
    disabled=$(/bin/launchctl print-disabled "$domain" 2>/dev/null) || disabled=''
    for service in "$@"; do
        check_service "$domain/com.apple.$service" || status=1
    done
}

# Only report the production connection state. A running apsd alone
# does not establish that the system has connected to the push service.
check_push() {
    /System/Library/PrivateFrameworks/ApplePushService.framework/apsctl status 2>/dev/null |
        LC_ALL=C /usr/bin/awk -F: '
            {
                key=tolower($1)
                val=tolower($2)
                gsub(/[[:space:]]/, "", key)
                gsub(/[[:space:]]/, "", val)
            }
            key=="connectionenvironment" { production = (val=="production") }
            production && key=="courierstatus" && val ~ /^(connected|disconnected|unknown|connecting)$/ {
                state=val
            }
            END { print "APNs production ", (state ? state : "状态不可用") }'
}

check_environment() {
    status=0
    printf '系统构建  %s\n' "$(/usr/bin/sw_vers -buildVersion)"
    printf '本机 UTC  %s\n' "$(/bin/date -u '+%Y-%m-%d %H:%M:%S')"
    if [ ! -x /System/Library/ExtensionKit/Extensions/AppleIDSettings.appex/Contents/MacOS/AppleIDSettings ]; then
        echo '未找到系统的 Apple 账户设置扩展。'
        status=1
    fi
    check_domain "gui/$(/usr/bin/id -u)" accountsd akd appleaccountd
    check_domain system akd apsd mobileactivationd trustd timed
    check_push
    for folder in 'Application Support' Preferences Caches; do
        dir="$HOME/Library/$folder"
        if [ ! -d "$dir" ] || [ ! -w "$dir" ] || [ ! -x "$dir" ]; then
            printf '用户目录不可用  Library/%s\n' "$folder"
            status=1
        fi
    done
    # Report only switch states. Proxy hosts and PAC URLs can be private.
    /usr/sbin/scutil --proxy 2>/dev/null | /usr/bin/awk '
        /^( *HTTPSEnable| *ProxyAutoConfigEnable| *ProxyAutoDiscoveryEnable| *SOCKSEnable) : 1$/ {
            print "已配置系统代理选项", $1
        }'
    # Apple Account hosts published by Apple Support, article 101555.
    for host in account.apple.com appleid.cdn-apple.com idmsa.apple.com gsa.apple.com; do
        check_account_host "$host" || status=1
        check_system_https "$host" || status=1
    done
    echo '请在「系统设置」侧栏确认登录状态。'
    return "$status"
}

usage() {
    echo 'QcomMacosAppleAccount.command [--check | --errors [YYYY-MM-DDTHH:MM:SSZ] | --web]' >&2
    exit 64
}

# Keep individual events separate. Timestamps alone do not establish causality.
account_errors() {
    if [ "$#" = 0 ]; then
        set -- --last 2m
    else
        format='%Y-%m-%dT%H:%M:%SZ'
        stamp=$(LC_ALL=C /bin/date -ju -f "$format" "$1" +%s 2>/dev/null) || usage
        [ "$(/bin/date -ur "$stamp" "+$format" 2>/dev/null)" = "$1" ] || usage
        set -- --start "@$((stamp - 60))" --end "@$((stamp + 60))"
    fi
    predicate='process IN {"akd","accountsd","appleaccountd","AppleIDSettings","AppleIDAuthAgent","System Settings","apsd","mobileactivationd"} AND eventMessage CONTAINS "Code="'
    {
        /usr/bin/log show --info --style compact --timezone UTC "$@" --predicate "$predicate" 2>/dev/null ||
            printf '\nLOG_UNAVAILABLE\n'
    } | LC_ALL=C /usr/bin/awk '
        /^LOG_UNAVAILABLE$/ { failed=1; exit }
        $1 ~ /^[0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9]$/ && $2 ~ /^[0-9][0-9]:[0-9][0-9]:[0-9][0-9][.][0-9][0-9][0-9]/ {
            stamp=$1 "T" substr($2,1,12) "Z"
            source=$4
            sub(/\[.*/, "", source)
            if ($4=="System" && $5 ~ /^Settings\[/) source="System Settings"
            if (source ~ /^(akd|accountsd|appleaccountd|AppleIDSettings|AppleIDAuthAgent|System Settings|apsd|mobileactivationd)$/)
                stamp=stamp " " source
            fields=""
            for (i=3; i<NF; i++) {
                if ($i !~ /^Domain=(AKUnderlyingADIErrors|AKAnisetteError|AKAuthenticationServerError|AKAuthenticationError|NSURLErrorDomain|APSErrorDomain|com[.]apple[.]MobileActivation[.]ErrorDomain|NSOSStatusErrorDomain)$/) continue
                code=$(i+1)
                sub(/[,;}]+$/, "", code)
                if (code !~ /^Code=-?[0-9]+$/) continue
                number=substr(code,6)
                if (length(number)<=11 && number+0 >= -2147483648 && number+0 <= 2147483647)
                    fields=fields " " substr($i,8) "=" number
            }
            if (fields) { print stamp fields; found=1 }
        }
        END {
            if (failed) { print "系统日志读取失败"; exit 1 }
            if (!found) print "未发现匹配的公开错误码。"
        }'
}

case "$#:${1-}" in
    0:) open_settings ;;
    1:--web) /usr/bin/open -b com.apple.Safari 'https://account.apple.com/' ;;
    1:--check) check_environment ;;
    1:--errors|2:--errors) shift; account_errors "$@" ;;
    *) usage ;;
esac
