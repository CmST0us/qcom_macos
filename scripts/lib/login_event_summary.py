"""Decode the fixed, numeric login summary from the guest's current boot."""
import re


_PREFIX = "[Q8B] loginlog "
_HEADER = re.compile(r"status=(\d) up=(\d{1,4}) scanned=(\d{1,5}) count=(\d{1,2}) "
                     r"od=(\d{1,5}) host=(\d{1,5}) agent=(\d{1,5}) login=(\d{1,5})")
_ROW = re.compile(r"pid=(\d{1,5}) kind=(\d{1,2}) code=(\d{1,5}) n=(\d{1,5}) "
                  r"first=(\d{1,4}) last=(\d{1,4})")
_ERRORS = {1: "统一日志不可用", 2: "日志查询失败", 3: "采样超出容量", 4: "查询超时", 5: "事件分组超限"}
_KINDS = {
    1: "OD 记录验证失败", 2: "OD 密码更改失败", 3: "OD 密码更改成功", 4: "OD 认证属性更新失败",
    5: "OD 密码质量或格式错误", 6: "开始 PAM 认证", 7: "PAM 认证失败", 8: "进入 PAM 账户检查",
    9: "PAM 账户检查失败", 10: "PAM 设置凭据失败", 11: "PAM 配置或初始化失败",
    12: "账户记录无效", 13: "账户受限或锁定", 14: "密码策略检查失败",
    15: "主目录检查失败", 16: "登录 shell 检查失败", 17: "APFS 记录查询失败",
    18: "SecurityAgent 认证失败提示", 19: "快速切换认证失败",
    20: "登录会话认证标志设置成功", 21: "登录会话认证标志设置失败",
    22: "OD 认证失败", 23: "OD 密码更改返回错误", 24: "OD 写入卷解锁记录失败",
    25: "OD 读取卷解锁记录失败", 26: "OD 卷解锁记录缺失", 27: "OD 密码属性缺失或无效",
    28: "OD 密码验证错误", 29: "OD 改密限制相关模板命中",
    30: "快速切换授权失败", 31: "快速切换用户资料缺失", 32: "快速切换无法联系 SecurityAgent",
    33: "PAM 初始化参数设置失败",
}


def report_loginlog(text):
    """Reject ambiguous, truncated or inconsistent observations as a unit."""
    invalid = "登录汇总不完整或格式错误"
    records = re.findall(re.escape(_PREFIX) + r"([^\n]*)\n", text)
    if _PREFIX not in text:
        return "本轮缺少登录汇总"
    if len(records) != text.count(_PREFIX):
        return invalid
    header = _HEADER.fullmatch(records[0])
    if not header:
        return invalid
    status, uptime, scanned, count, directory, host, agent, login = map(int, header.groups())
    if (not 1 <= uptime <= 1440 or scanned > 65536 or count > 48 or count != len(records) - 1
            or scanned != directory + host + agent + login):
        return invalid
    if status:
        return _ERRORS.get(status, invalid) if not scanned and not count else invalid

    rows = []
    seen = set()
    remaining = scanned
    for line in records[1:]:
        match = _ROW.fullmatch(line)
        if not match:
            return invalid
        pid, kind, code, repeats, first, last = map(int, match.groups())
        key = pid, kind, code
        if (key in seen or pid < 2 or kind not in _KINDS or not 1 <= repeats <= remaining
                or not first <= last <= uptime or (repeats == 1 and first != last)
                or (code and kind not in (1, 4, 7, 9, 10, 22, 23, 24, 25, 33))):
            return invalid
        seen.add(key)
        remaining -= repeats
        error = f" 错误码={code}" if code else ""
        rows.append(f"[Login 事件] PID={pid} {_KINDS[kind]}{error} 次数={repeats} "
                    f"首次={first}s 末次={last}s")
    summary = (f"系统运行时间={uptime}s 日志条目={scanned} 匹配分组={count} "
               f"opendirectoryd={directory} authorizationhost={host} SecurityAgent={agent} loginwindow={login}")
    return "\n".join([summary, *rows])
