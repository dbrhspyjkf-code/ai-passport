# menu-stable —— 菜单版专用固件（长期保存分支）

用户 2026-12-06 拍板的稳定日常用固件：**Hermes 对讲 + 小智对话 双行菜单 + 想法 v3.4**。
基线 = 308c750（2026-12-05 21:22，合体线 f3a82ab 之前的最后形态），外加唯一的
hello.token 最小补丁（hub 自 12-06 起 LAN/公网都查 token，缺=bad_token）。

设备当前刷的就是本分支（2026-12-06 深夜验证：菜单正常、MQTT 6.3s 连接、空闲 free 40K）。

## 重建/重刷步骤（本机）

```bash
git worktree add /tmp/menu-fw menu-stable
cp ~/Projects/folo-ai-passport-xiaozhi/sdkconfig /tmp/menu-fw/                      # 本地文件不随 git
cp ~/Projects/folo-ai-passport-xiaozhi/main/display/home/hermes_token.h /tmp/menu-fw/main/display/home/
cd /tmp/menu-fw
source ~/esp-idf-v6.1/export.sh
~/.espressif/python_env/idf6.1_py3.14_env/bin/python ~/esp-idf-v6.1/tools/idf.py build
~/.espressif/python_env/idf6.1_py3.14_env/bin/python ~/esp-idf-v6.1/tools/idf.py -p /dev/cu.usbmodem12401 flash
# 刷完 esptool --after hard-reset chip-id 再复位一次（本板 flash 尾部 reset 常不生效）
```

注意：
- hermes_token.h（git-ignored）= Pi `~/.hermes/.env` 的 GADGET_ACCESS_TOKEN 同值；NVS "hermes"/"tok"
  已有 token 时编译期值只作兜底。
- 升级 hub 门禁 token 时须同步换 hermes_token.h 重编，或先删 NVS tok。
- 合并线全部后续修复在 main（8K 栈/门槛重试/开麦错峰/SO_SNDTIMEO/懒恢复），TTS bad_alloc 未解。
