#!/usr/bin/env python3
"""把一个「按地址的整机包」发布成官方恢复包（市场首页「设备救援」入口的数据源）。

为什么单独一个脚本、而不走 MCP `upload_firmware`：
  · MCP 那套吃的是开发者令牌 `sdg_`，且只能建**新**固件；
  · 官方恢复包要的是 `PATCH /admin/firmwares/:id/recovery`，那条路只认
    后台 access token（`Authorization: Bearer`，与前台同一套签名）；
  · 恢复包还必须是「已上架且公开」+「有 parts（整机包）」两条硬门槛
    （server/src/lib/firmwarePolicy.ts::assertRecoveryEligible、
     routes/admin.ts::recovery_needs_parts）。

恢复包的内容口径（本仓库当前形态）：
  bootloader@0x0 + partition-table@0x8000 + launcher@0x10000 + otadata@0x310000
  —— 也就是平台「默认文件」（SystemAsset）那四份，与其它固件刷机时平台自己拼的
  引导层完全同源。刷完 = 出厂启动器 + 4 个空槽，装过的 app 与数据被清空。

⚠️ 一个必须知道的坑：整片擦除的闸门是「覆盖 0x0 **且** 覆盖 0x8000」
（js/esp-flasher.js::coversBootloader）。真实 bootloader 只有 ~20KB，所以
**只写 bootloader 不留分区表**那份包会被判「不带引导层」而跳过擦除 ——
恢复包必须四段齐全，缺一段就成了「说得狠、其实没清」的假恢复。

用法：
  python3 publish_recovery_pkg.py \
    --firmware-id cmu4y1tlv001plx01tqql4zu7 \
    --name "谷仓电子徽章 · 官方恢复包" \
    --version 2.0.41 \
    --desc-zh "安装回出厂固件，装过的应用与数据会被清空。" \
    --desc-en "Installs the factory firmware — installed apps and data are erased." \
    --part 0x0:$L/build/bootloader/bootloader.bin \
    --part 0x8000:$L/build/partition_table/partition-table.bin \
    --part 0x10000:$L/build/SDGOODS_LAUNCHER.bin \
    --part 0x310000:$OTADATA \
    --set-recovery

  （--resize-otadata 可自动生成一份全 0xFF 的 8192B otadata，省得手搓。）

认证：邮箱验证码走 Mailpit（默认 ops@sdgoods.dev，staff 账号）。验证码**只能从
Subject 里取** —— 整封 JSON 的 Date 微秒也含连续数字，按「全篇第一个 N 位数」取会
取到时间戳（实测踩过，verify 直接 400）。
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import sys
import time
import urllib.error
import urllib.request

DEFAULT_API = "http://127.0.0.1:8080/api"
DEFAULT_MAILPIT = "http://127.0.0.1:8025"
DEFAULT_EMAIL = "ops@sdgoods.dev"


def opener() -> urllib.request.OpenerDirector:
    """绕过沙箱代理直连本机（本地栈必须这么走，见技能 sdgoods-backend-e2e）。"""
    return urllib.request.build_opener(urllib.request.ProxyHandler({}))


OP = opener()


def call(method: str, url: str, body=None, token: str | None = None,
         raw: bytes | None = None, content_type: str = "application/json",
         timeout: int = 180):
    headers = {}
    data = None
    if raw is not None:
        data = raw
        headers["Content-Type"] = content_type
    elif body is not None:
        data = json.dumps(body).encode()
        headers["Content-Type"] = "application/json"
    if token:
        headers["Authorization"] = "Bearer " + token
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with OP.open(req, timeout=timeout) as r:
            payload = r.read()
            try:
                return r.status, json.loads(payload)
            except Exception:
                return r.status, payload
    except urllib.error.HTTPError as e:
        payload = e.read()
        try:
            return e.code, json.loads(payload)
        except Exception:
            return e.code, payload


def die(msg: str) -> None:
    print("✗ " + msg, file=sys.stderr)
    sys.exit(1)


def login(api: str, mailpit: str, email: str) -> str:
    code, res = call("POST", f"{api}/admin/auth/request-code", {"email": email})
    if code != 200:
        die(f"request-code 失败 HTTP {code}: {res}")
    print(f"  已请求验证码 → {email}")

    deadline = time.time() + 30
    vc = None
    while time.time() < deadline and not vc:
        _, lst = call("GET", f"{mailpit}/api/v1/messages?limit=50")
        for m in (lst or {}).get("messages", []):   # 已按时间倒序
            if email not in json.dumps(m.get("To"), ensure_ascii=False):
                continue
            hit = re.findall(r"(?<!\d)(\d{4})(?!\d)", m.get("Subject", ""))
            if hit:
                vc = hit[0]
                break
        if not vc:
            time.sleep(1)
    if not vc:
        die("Mailpit 里取不到验证码（30s 超时）")
    print(f"  取到验证码 {vc}")

    code, res = call("POST", f"{api}/admin/auth/verify", {"email": email, "code": vc})
    if code != 200:
        die(f"verify 失败 HTTP {code}: {res}")
    role = (res.get("user") or {}).get("role")
    if role not in ("ADMIN", "MODERATOR"):
        die(f"这个账号没有后台权限：role={role}")
    print(f"  登录成功 role={role}")
    return res["accessToken"]


def upload_part(api: str, token: str, path: str, name: str) -> dict:
    """presign → PUT 原始字节 → 返回 parts 里要的那几个字段（存的是 key 不是 URL）。"""
    blob = open(path, "rb").read()
    sha = hashlib.sha256(blob).hexdigest()
    code, res = call("POST", f"{api}/uploads/presign", {
        "kind": "firmware", "contentType": "application/octet-stream",
        "sizeBytes": len(blob), "filename": name,
    }, token=token)
    if code != 200:
        die(f"presign 失败（{name}）HTTP {code}: {res}")
    code, _ = call("PUT", res["uploadUrl"], raw=blob,
                   content_type="application/octet-stream")
    if code not in (200, 201, 204):
        die(f"PUT 失败（{name}）HTTP {code}")
    print(f"  ↑ {name:28} {len(blob):>9}B  sha256={sha[:16]}  key={res['key']}")
    return {
        "address": None,  # 由调用方填
        "fileName": name,
        "fileUrl": res["key"],
        "fileSha256": sha,
        "sizeBytes": len(blob),
    }


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--api", default=DEFAULT_API)
    ap.add_argument("--mailpit", default=DEFAULT_MAILPIT)
    ap.add_argument("--email", default=DEFAULT_EMAIL)
    ap.add_argument("--firmware-id", required=True)
    ap.add_argument("--name")
    ap.add_argument("--version")
    ap.add_argument("--desc-zh")
    ap.add_argument("--desc-en")
    ap.add_argument("--part", action="append", default=[],
                    help="烧录地址:文件路径，可重复；如 0x0:build/bootloader/bootloader.bin")
    ap.add_argument("--resize-otadata", action="store_true",
                    help="把 otadata 段补齐成 8192B（不足则用 0xFF 补）")
    ap.add_argument("--set-recovery", action="store_true",
                    help="最后把它设为官方恢复包（同板型互斥、自动 official）")
    ap.add_argument("--dry-run", action="store_true", help="只打印将要提交的内容，不写库")
    a = ap.parse_args()

    if not a.part:
        die("至少要给一个 --part")

    parts = []
    for spec in a.part:
        addr, _, path = spec.partition(":")
        if not path or not os.path.isfile(path):
            die(f"--part 格式不对或文件不存在：{spec}")
        parts.append((int(addr, 16), path))

    print(f"[1/5] 后台登录（{a.email}）")
    token = login(a.api, a.mailpit, a.email)

    print(f"[2/5] 上传 {len(parts)} 段")
    rows = []
    for addr, path in sorted(parts):
        name = os.path.basename(path)
        if "otadata" in name.lower() and a.resize_otadata:
            blob = open(path, "rb").read()
            if len(blob) < 8192:
                path = "/tmp/_otadata_padded.bin"
                open(path, "wb").write(blob + b"\xff" * (8192 - len(blob)))
                print(f"  （otadata 补齐 {len(blob)} → 8192B）")
                name = "otadata@0x%06x.bin" % addr
        r = upload_part(a.api, token, path, name)
        r["address"] = addr
        rows.append(r)

    body: dict = {"hardware": "sdgoods", "parts": rows}
    if a.name:
        body["name"] = a.name
    if a.version:
        body["version"] = a.version
    if a.desc_zh:
        body["descZh"] = a.desc_zh
    if a.desc_en:
        body["descEn"] = a.desc_en

    if a.dry_run:
        print("[dry-run] 将要 PATCH 的内容：")
        print(json.dumps(body, ensure_ascii=False, indent=2)[:2000])
        return

    print("[3/5] 替换该固件的整包分段")
    code, res = call("PATCH", f"{a.api}/admin/firmwares/{a.firmware_id}", body, token=token)
    if code != 200:
        die(f"PATCH 固件失败 HTTP {code}: {res}")
    print(f"  ✓ {res.get('name')}  v{res.get('version')}  "
          f"size={res.get('sizeBytes')}  official={res.get('official')}")

    if a.set_recovery:
        print("[4/5] 设为官方恢复包")
        code, res = call("PATCH", f"{a.api}/admin/firmwares/{a.firmware_id}/recovery",
                         {"recovery": True}, token=token)
        if code != 200:
            die(f"设恢复包失败 HTTP {code}: {res}")
        print(f"  ✓ recovery={res.get('recovery')} official={res.get('official')}")
    else:
        print("[4/5] 跳过恢复包标记（--set-recovery 未给）")

    print("[5/5] 回读校验（走市场那条公开接口）")
    code, res = call("GET", f"{a.api}/firmwares/recovery")
    item = (res or {}).get("item")
    if not item:
        die("GET /firmwares/recovery 返回空 —— 市场「设备救援」入口不会亮")
    print(f"  生效的恢复包：{item.get('name')}  v{item.get('version')}  size={item.get('sizeBytes')}")
    for p in item.get("parts") or []:
        print(f"    · {p.get('fileName'):30} @0x{(p.get('address') or 0):06x}  {p.get('sizeBytes')}B")

    # 市场刷机真正读的是 download 接口，所以校验必须走它：
    # declared 必须 true（地址按声明走，不被平台改成槽），四段一段都不能少。
    code, res = call("POST", f"{a.api}/firmwares/{a.firmware_id}/download", {})
    if code != 200:
        die(f"download 失败 HTTP {code}: {res}")
    if res.get("declared") is not True:
        die(f"declared 不是 true（={res.get('declared')}）—— 落点会被平台改写，恢复包会被削成一段")
    got = {int(p["address"]): int(p["sizeBytes"]) for p in res.get("parts") or []}
    want = {r["address"]: r["sizeBytes"] for r in rows}
    if got != want:
        die(f"download 回的分段与上传不一致\n  上传={want}\n  下载={got}")
    # 过得了整片擦除闸门（覆盖 0x0 且覆盖 0x8000）才叫真恢复；否则刷完不清数据，
    # 与「设备救援」那句「会清空已装 app 与数据」自相矛盾。
    if not (any(x == 0 for x in got) and any(x <= 0x8000 < x + got[x] for x in got)):
        die("这份包过不了整片擦除闸门（需同时覆盖 0x0 与 0x8000）—— 刷完不会清数据，是假恢复")
    print(f"  ✓ declared=true，{len(got)} 段地址全对，且过得了整片擦除闸门")
    print("\n✓ 完成。真机验收：市场首页点「一键恢复」，确认步骤3 是「清空设备数据」而不是「已跳过」。")


if __name__ == "__main__":
    main()
