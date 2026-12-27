# 软件更新协议

最后更新：2026-12-26 13:25:04 CST

客户端通过 GitHub 托管的签名清单选择本平台的新版本，安装包保存在 Release 附件。正式源为：

```text
https://raw.githubusercontent.com/OverDriveHuang/SeriousShot/main/updates/stable.json
```

更新支持需要在构建中配置可信的 `HDRSHOT_UPDATE_PUBLIC_KEY` 和 `HDRSHOT_UPDATE_KEY_ID`。公钥可公开；私钥仅在离线发行环节签发目录、Mac 完整包及其更新条目，不能放入仓库或客户端。未配置可信公钥时，更新器不会接受远端更新。第一个包含更新器的版本需要手工安装。

正式公钥见 [`updates/stable.public`](../updates/stable.public)，key ID 为 `stable-20261013`。Mac 0.1.5 是首个包含正式更新信任的版本。

## 版本与发行状态

Mac 0.1.7 开始采用下述签名清单复核策略。Windows 0.1.6 及更早的已发行客户端仍保留原有 Release API 校验行为。

版本格式为三个以点分隔的非负整数，不允许前导零、溢出或预发布后缀。按主版本、次版本、修订号依次比较数值。只接受 GitHub Release 的 `draft=false`、`prerelease=false`；Latest 标记不替代这两个条件。Mac与Windows可以指向不同的正式Release。

清单使用 `schema_version=1` 的 envelope，字段为 `key_id`、`payload_base64`、`signature_base64`。Ed25519签名覆盖固定前缀 `SeriousShot.UpdateCatalog.v1` 加解码后的payload原字节。客户端先验签再解析，不能在签名后手工改版本或链接。

payload 包含 `product=SeriousShot`、`channel`、递增的目录 `revision` 和 `targets`。每条目标包含平台、架构、三段版本、最低系统、Release tag/ID、附件 ID/名称/永久直链、大小、SHA-256、正式发布状态和安装协议版本。目录revision用于阻止旧目录回放，与软件三段版本号分别维护。

新版客户端以本次成功读取并验签的清单作为更新授权依据，检查、下载前和安装前不再强制请求 GitHub Release REST API。发布工具仍核对正式 Release 状态、资产身份和摘要；下载完成后客户端核对大小和 SHA-256。安装前重新读取并验签清单，重新选择完整候选；候选撤回、变更、不再兼容或读取失败时保留当前程序并提示重试或手动下载。有效 304 必须绑定已验签缓存；低 revision、同 revision 异内容及坏签名均拒绝。撤回以本次读取结果为边界，不能保证 CDN 缓存或读取之后并发变化的瞬时生效。更新清单签名在Windows和Mac共用，不能代替Apple代码签名、公证或Windows Authenticode，也不会绕过系统安全判断。

## 构建和签名工具

`hdrshot_update_catalog_tool` 提供本地签名和验证：

```text
hdrshot_update_catalog_tool sign PAYLOAD_JSON SECRET_KEY KEY_ID NEW_OUTPUT
hdrshot_update_catalog_tool sign-sparkle TARGET_JSON DMG SECRET_KEY NEW_SIGNED_TARGET_JSON
hdrshot_update_catalog_tool verify-sparkle SIGNED_TARGET_JSON DMG PUBLIC_HEX_FILE [NEW_FEED_XML]
hdrshot_update_catalog_tool verify ENVELOPE PUBLIC_HEX_FILE KEY_ID CHANNEL
```

私钥文件为64字节原始Ed25519私钥；公钥文件为32字节公钥的64位hex文本。`generate-test-key`仅为隔离测试生成密钥；测试信任不能直接用作正式信任。

测试目录为 `updates/testing.json`，需要显式隔离构建；正式构建不会读取它。测试和正式清单均只引用正式Release。发布时先上传并核验安装包，再生成／签名并更新相应清单；保留其他平台条目，防止并发发行互相覆盖。

测试构建使用独立的更新数据目录。Windows 测试构建还将设置、日志和默认截图目录放在应用数据目录的 `testing` 子目录下；测试版本之间沿用同一目录，升级会保留测试配置。带 `testing` 的 ZIP 仅供测试渠道使用，不是正式 Windows 版本。

### macOS 完整包与 Sparkle

0.2.8 及更早版本通过原有 DMG 流程完成过渡。内置 Sparkle 的客户端继续用同一份有签名的目录检查、下载和确认撤回。目录中的 Mac 目标增加 `sparkle_ed_signature` 和 `sparkle_feed_signature`，分别为最终 DMG 与固定单条 appcast 正文的 Ed25519 签名，采用 Base64。公钥与目录验签公钥相同。签名后不得再修改镜像或模板。旧版和 Windows 能读取扩展目录。缺失或无效的签名不允许新版 Mac 自动安装。

完整包先在后台下载一次。用户确认后，客户端重新取目录，核对回执、文件、版本、架构和 Apple Developer ID 签名。短期回环服务仅在 `127.0.0.1` 的随机端口向 Sparkle 提供当前签名条目与已验证的包，不对局域网开放。Sparkle 独立验签、解包。安装前客户端最后一次核对目录与忙闲，批准后才退出并重开。没有差分包或额外的线上 appcast。点「稍后」或在确认前退出不会启动安装。

新版本完成初始化后才清理旧缓存。若更新未完成，重新检查后再选择安装。若新版无法启动，可从发布页手动安装可信的完整版本。已经替换且启动失败时，不能依赖自动降级。启用严格签名验证后，更换公钥或模板前应先制定兼容过渡并用旧客户端验收。

### Windows

Windows自动覆盖必须在原生事务验收后显式开启 `HDRSHOT_WINDOWS_UPDATE_NATIVE_VALIDATED`；默认关闭。首次部署可信源和平台验证应在宣告更新可用之前完成。

兼容旧客户端继续保留 schema_version=1、stable URL、原正式 key ID／公钥、全部 Release／asset 身份字段及 installer_protocol=1。旧 0.1.5／0.1.6 无需逐版本安装，可在平台、最低系统及协议兼容时直接选择更高版本；旧二进制原有 Release API 调用和限流约束仍存在。撤回不使已安装版本自动降级，通常通过更高版本修复。
