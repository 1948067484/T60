T60G / ZX279131 7.3.7 — PON 注册 + OMCI + 数据面上网测试固件
================================================================

本固件基于 ZWRT-t60g Linux 7.3.7 initramfs，已包含：
- /lib/modules/7.3.7/zx279131-pon.ko  （自研 PON 驱动，含数据面 DMA / T-CONT / GEM）
- /root/t60g-omci/omci1.ko            （cb 版 OMCI 模块：硬件落盘 + TX 长度修复）
- /root/t60g-omci/zx279131-pon.new44.ko（与 /lib/modules 同源码的预编译驱动）
- /root/t60g-omci/gn28wr              （GN28L95 激光/页面寄存器工具）
- /root/t60g-omci/start.sh            （启动 PON + O5 等待 + 加载 OMCI）
- /root/t60g-omci/stop.sh             （关闭激光并卸载模块）

默认不自动开激光、不自动加载 OMCI，不会干扰路由启动网络。

使用方法（SSH 登录 T60G 后执行）：

  /root/t60g-omci/start.sh <SN> <LOID>
  # 不带参数时使用占位 SN/LOID（ZTEG00000000 / 0000000000000000），需自行传入真实值
  # 第三个参数可手动指定 ONU-ID/txgem；默认从驱动 status 的 "onu-id N" 解析
  # 查看状态：
  cat /sys/kernel/debug/zx279131-pon/status
  dmesg | grep -E 'omci1|zx279131'
  # 结束测试，关闭激光：
  /root/t60g-omci/stop.sh

数据面（VLAN 2025 仅为本次运营商业务 VLAN 示例，按实际业务修改）：

  ip link set pon0 up
  ip link add link pon0 name pon0.2025 type vlan id 2025
  ip link set pon0.2025 up
  pppd plugin pppoe.so nic-pon0.2025 user <PPPoE账号> password <密码> \
       noauth defaultroute usepeerdns mtu 1492 mru 1492 nodetach
  # ppp0 拿到地址后开启转发/NAT：
  echo 1 > /proc/sys/net/ipv4/ip_forward
  iptables -t nat -A POSTROUTING -o ppp0 -j MASQUERADE
  iptables -A FORWARD -i br-lan -o ppp0 -j ACCEPT
  iptables -A FORWARD -i ppp0 -o br-lan -j ACCEPT

注意事项：
- ZX279131 没有 NPU/NPPT，驱动不访问 NPPT 0x19000000。
- 老光猫同时在线时不要开激光，避免 PON 冲突。
- 本固件不写 NAND，用于 TFTP/initramfs 启动测试；当前开机自动上网/持久化尚未完成，
  上述配置为运行态，重启后需重新执行（后续会接入 LuCI/UCI 持久化）。
- 源码与脱敏进展：https://github.com/1948067484/T60
