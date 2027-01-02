#!/bin/sh
# Run in the signed-in desktop session. Only System Settings handles sign-in.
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

check_environment() {
    status=0
    printf '本机 UTC  %s\n' "$(/bin/date -u '+%Y-%m-%d %H:%M:%S')"
    if [ ! -x /System/Library/ExtensionKit/Extensions/AppleIDSettings.appex/Contents/MacOS/AppleIDSettings ]; then
        echo '未找到系统的 Apple 账户设置扩展。'
        status=1
    fi
    # launchd can register a job without starting it until the first request.
    session="gui/$(/usr/bin/id -u)"
    for service in "$session/com.apple.accountsd" "$session/com.apple.akd" \
        "$session/com.apple.appleaccountd" system/com.apple.trustd system/com.apple.timed; do
        if /bin/launchctl print "$service" >/dev/null 2>&1; then
            printf '%s  已注册\n' "${service##*/}"
        else
            printf '%s  未能确认注册\n' "${service##*/}"
            status=1
        fi
    done
    # Apple Account hosts published by Apple Support, article 101555.
    for host in account.apple.com appleid.cdn-apple.com idmsa.apple.com gsa.apple.com; do
        check_account_host "$host" || status=1
    done
    echo '请在「系统设置」侧栏确认登录状态。'
    return "$status"
}

case "$#:${1-}" in
    0:) open_settings ;;
    1:--check) check_environment ;;
    *) echo 'QcomMacosAppleAccount.command [--check]' >&2; exit 64 ;;
esac
