# 虚拟机服务器运行与验收记录

日期：2026-11-07；账号：niexihang；主机：192.168.157.129。

源码：`/home/niexihang/shortvideo-server`；数据：`/srv/shortvideo`。

## 日常启停

登录虚拟机后，以 niexihang 执行，不要加 sudo。服务托管后台运行，不必再手动运行同名二进制占用 8080。

启动两个进程：

```bash
systemctl --user start shortvideo-server shortvideo-worker
```

关闭两个进程：

```bash
systemctl --user stop shortvideo-server shortvideo-worker
```

重启、查看状态：

```bash
systemctl --user restart shortvideo-server shortvideo-worker
systemctl --user status shortvideo-server shortvideo-worker --no-pager
```

查看实时日志（Ctrl+C 只退出日志查看，不停止服务）：

```bash
journalctl --user -u shortvideo-server -u shortvideo-worker -f
```

健康检查：

```bash
curl -i http://192.168.157.129:8080/healthz
```

已配置用户级服务，未启用开机自启动，也未修改用户 linger 策略；重启虚拟机后登录账号，再执行启动命令。这两个服务依赖 MySQL，关闭它们不会关闭 MySQL。

## 编译和配置

```bash
cd ~/shortvideo-server
systemctl --user stop shortvideo-server shortvideo-worker
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DOPENSSL_INCLUDE_DIR=/usr/include -DOPENSSL_CRYPTO_LIBRARY=/usr/lib/x86_64-linux-gnu/libcrypto.so -DOPENSSL_SSL_LIBRARY=/usr/lib/x86_64-linux-gnu/libssl.so
cmake --build build -j2
ctest --test-dir build --output-on-failure
systemctl --user start shortvideo-server shortvideo-worker
```

逐条确认成功后再继续。显式选择系统 OpenSSL 3，避免 /usr/local 中 OpenSSL 1.1 与 MySQL 8.4 链接的 libcrypto.so.3 混用。

实际配置文件：`config/local.conf`，权限为 600。项目数据库账号的随机密码已保存在此文件；不需要再次输入占位密码，也不要把此文件提交到 Git。原配置备份是 `config/local.conf.before-validation-*`，它保留了修改前的占位密码，不是可直接启动的新配置。新部署可将 `config/server.conf.example` 复制为 `config/server.conf`，填写数据库密码，并将 `public_base_url` 改为客户端可访问的地址。

本轮补装 nlohmann-json3-dev；其余编译和媒体依赖已经存在。没有升级系统或重启主机。

## 真实测试结果

- Ubuntu GCC 11.4 完整编译两个程序成功，协议/Keep-Alive 头语义/重试策略单测 1/1 通过。
- 真实登录、注销、跨用户权限、并发配额、取消幂等、同 socket 长连接测试通过。
- 视频 6：720p 有音轨，READY，2 档、6 个分片。
- 视频 7：720p 无音轨，READY，2 档、6 个分片。
- 视频 8：1080p 有音轨，READY，3 档、9 个分片。
- 上述集成测试覆盖上传中断重传、完整发布、HEAD、Range/416、安全路径、TCP 半关闭、并发下载及注销撤销播放票据；ffprobe 检查关键帧和跨档时间对齐通过。
- 视频 9：只终止本测试的 FFmpeg 子进程制造临时故障，实测退避约 5.6 秒、10.5 秒，3 次后 FAILED，符合有限重试策略。
- 视频 10：转码时重启 Worker，恢复后 attempt=2，发布 `10/v2/master.m3u8`，READY。
- 视频 11：无效视频输入，attempt=1 即 FAILED，未浪费自动重试次数。
- 停止两个服务后端口关闭；重新启动后两个服务 active，HTTP 200。
- Windows 主机访问 `http://192.168.157.129:8080/healthz` 返回 200、ok=true。

测试样片位于 `test-output/validation-*.mp4`；测试账号、视频、失败日志和各次转码目录保留，便于复查。上述 FAILED 是故障测试的预期结果。没有进行容量压力测试，也没有启动或修改 Windows Qt 播放器，不能据此声称 Qt 自动码率切换已验证。

修正：Database.cpp 原先通过预处理语句执行 START TRANSACTION，被 MySQL 8.4 拒绝。现改用 mysql_real_query 执行固定事务命令，用户参数仍使用预处理绑定。旧文件备份在 `.source-backups/`，本机参考文档同步更新。

验收结束时两个服务保持运行，方便继续用 Windows 客户端测试。集成脚本打印的播放 URL 已随测试账号注销失效；手工播放需要重新登录并申请播放地址。
