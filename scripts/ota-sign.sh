#!/usr/bin/env bash
# 给槽镜像签名，产出 wb-ota 能直接消费的 update.img：
#   update.img = rootfs.ext2 (8MB) || Ed25519(sig64) over sha256(rootfs.ext2)
#
# 签名在宿主用 openssl 做（项目自研的 ed25519 只有验签实现，在客户机里）。
# 默认用仓库里的测试私钥（package/wb-ota/keys/ota.key，仅开发/测试用）。
#
# 用法：
#   ./scripts/ota-sign.sh <rootfs.ext2> <out update.img>
#   KEY=/path/to/ota.key ./scripts/ota-sign.sh ...
set -euo pipefail
source "$(dirname "$0")/lib.sh"

ROOTFS=${1:?用法: ota-sign.sh <rootfs.ext2> <update.img>}
OUT=${2:?用法: ota-sign.sh <rootfs.ext2> <update.img>}
KEY=${KEY:-$ROOT/package/wb-ota/keys/ota.key}

require_cmd openssl
require_cmd sha256sum
[[ -f $ROOTFS ]] || die "找不到镜像 $ROOTFS"
[[ -f $KEY ]]    || die "找不到私钥 $KEY"

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

openssl dgst -sha256 -binary -out "$TMP/digest.bin" "$ROOTFS"
openssl pkeyutl -sign -inkey "$KEY" -rawin -in "$TMP/digest.bin" -out "$TMP/sig.bin"
[[ $(stat -c %s "$TMP/sig.bin") -eq 64 ]] || die "签名长度不是 64 字节"

cat "$ROOTFS" "$TMP/sig.bin" > "$OUT"
log "update.img = $OUT"
info "payload  $(stat -c %s "$ROOTFS") 字节 ($(sha256sum "$ROOTFS" | cut -c1-16)…)"
info "签名     $(python3 -c "import sys;print(open('$TMP/sig.bin','rb').read().hex())" | cut -c1-32)…（Ed25519）"
info "总大小   $(stat -c %s "$OUT") 字节"
