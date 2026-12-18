## v20.10：占位符令牌换 `[[P1]]`、还原后补空格

v20.9 首次实机（Win10 19045）跑出来两个副作用，都出在引擎行为上：

**一、`[[1]]` 出现在句首会被当成列表编号**

```
[Q] 待译(20字): [[1]] message macros
[R] {"translatedText":"1. \u804c\u80fd" ...}      <- 方括号整个被吃掉
[P] 占位符没全回来, 这一段丢掉保护重翻
```

引擎把 `[[1]]` 读成"第 1 条"，输出 `1. 职能`。令牌里加个字母变成 `[[P1]]` 就不再像编号。
还原时 `P` 可有可无（`[[P1]]`、`[[p1]]`、`[[1]]`、`[[ 1 ]]` 全认），所以引擎把 P 丢了也能还原。

**二、标识符两侧的空格没了**

保护前原文本来有空格，但引擎在令牌处把空格吃了，还原后就成了：

```
要激活API，请在包含<addin.h>之前定义UNICODE和/或_UNICODE。
```

改法：`restore_code()` 落笔时看两侧——若外侧是汉字（U+3400–4DBF / U+4E00–9FFF）、内侧是可见 ASCII
（0x21–0x7E，不能只认字母数字，否则 `<addin.h>` 这种以尖括号开头的会漏），就补一个空格。
现在是：

```
要激活 API，请在包含 <addin.h> 之前定义 UNICODE 和/或 _UNICODE。
```

首次实机的完整效果（`[P]` 行）：

| 段 | 保护 | 还原 |
|---|---|---|
| `To activate the API, define UNICODE and/or _UNICODE before including <addin.h>.` | 4 处 | 4/4 |
| `An add-in module is built like a DLL file ...` | 1 处（DLL） | 1/1 |
| `Note that the IDE will only look for installed add-ins ...` | 1 处（IDE） | 1/1 |
| `Pelles C Add-In SDK` | 1 处（SDK） | 1/1 |
| `New project types for AddIn_GetProjectType macro.` | 1 处 | 1/1 |
| `API message macros` | 1 处 | **失败**（即上面那条） |

v20.9 时九段成功、一段走退路。换成 `[[P1]]` 并补空格后，Win10 19045 复测 **10/10 全部还原**，
一次退路都没走（也就没有多花额度）：

```
[P] 保护 4 处代码, 第 1 处: API
[P] 占位符全部还原 4/4
[S] 本块译文(49字): 要激活 API，请在包含 <addin.h> 之前定义 UNICODE 和/或 _UNICODE。
```

`job done ok=10/10 用时 3438 ms`。`API functions` 也顺带修好了留白（原来 `API功能`，现在 `API 功能`）。

引擎自身还留了一个毛病：`API message macros` 被翻成 `API 条消息模板`（多出量词"条"），
那是 MyMemory 把 message 当可数名词处理的语序问题，跟占位符无关。

体积：x64 737,792 / x86 771,584。

## v20.9：代码标识符占位符保护（`<addin.h>` 不再被挪到句尾）

MyMemory 是段级机翻，它不知道哪一段是代码。原文：

```
To activate the API, define UNICODE and/or _UNICODE before including <addin.h>.
```

返回：

```
要激活 API，请在包含  之前定义 UNICODE 和/或 _UNICODE<addin.h>。
```

`<addin.h>` 被整块挪到句尾，原位剩两个空格，句子读不通。这不是网络层问题，
是引擎的语序重排把紧贴文字的标识符当成了可搬动的成分。

**做法**：送翻前把标识符换成纯 ASCII 占位符 `[[1]] [[2]]`，让引擎只当它是编号；
译文回来后按容错规则还原。选 ASCII 方括号而不是 `⟦⟧` 这类花符号——后者 UTF-8 下是三个字节、
`%XX` 编码后是九个字符，引擎很容易拆开或吃掉；`[[1]]` 编码后只有 `%5B%5B1%5D%5D`。

送出去的实际内容变成：

```
To activate the [[1]], define [[2]] and/or [[3]] before including [[4]].
     [[1]] = API    [[2]] = UNICODE    [[3]] = _UNICODE    [[4]] = <addin.h>
```

识别规则（刻意保守，正常英文单词一律不碰）：

| 形态 | 例子 | 规则 |
|---|---|---|
| 带下划线 | `_UNICODE`、`AddIn_GetProjectType` | 含 `_` 即保护 |
| 尖括号组 | `<addin.h>` | `<`…`>` 内无空格、长度 ≤48，整块连尖括号保护 |
| 文件名 | `addin.h`、`hhctrl.ocx` | 末段点后 1~5 个字母 |
| 全大写 | `API`、`DLL`、`IDE`、`UNICODE` | 只有大写且长度 ≥2 |
| 大小写+数字混排 | `TLSv1.2`、`Win10`、`0x7E04` | 三种字符都出现 |
| 不保护 | `add-in`、`Pelles`、`Addins`、`end.` | 普通词/连字符词/句末点 |

**还原**容忍空格（`[ [ 1 ] ]`、`[[ 1 ]]` 都认）。只要有一处没回来，就判定这次不可信：
这一段丢掉保护、按原文再翻一次——宁可标识符位置丑，也不能把 `[[2]]` 原样写进页面。
连续失败 3 次则整个进程关掉保护（`[P] 占位符连续失败 3 次`），避免每条白烧两次额度。

**缓存格式升到 v2**：旧 `*.chmtrans.txt` 里的译文是标识符被挪位的那一版，而缓存 key 是按
原文算的、照样会命中，用户会以为没修好。所以 `dc_load()` 只认 `#ChmTrans-Cache v2`，
见到 v1 直接删文件并写日志 `[K] 旧版缓存(v1)不兼容, 已删除, 下次翻译重建`，下一轮由
`dc_append()` 重新补表头。**不需要手工删缓存。**

新增日志（`[P]` 前缀）：`保护 N 处代码, 第 1 处: ...` / `占位符全部还原 N/N` /
`占位符没全回来, 这一段丢掉保护重翻`。

体积：x64 737,280 / x86 771,072（各 +3,072 字节，纯代码）。

## v20.8：缓存读回的 CRLF 错位（命中后每段多 4 字、末尾掉一个字）

v20.7 的日志里 10 段全部命中缓存，但 `apply` 打印的字数比翻译阶段产出的恒定多 4：

```
本帮助文档介绍了…加载项 API。      -> 40 字(首次)  /  44 字(缓存命中)
API功能                            ->  5 字         /   9 字
Pelles C 加载项 SDK                -> 16 字         /  19 字（+3）
```

原因在 `dc_load()`：`dc_append()` 每条记录用 `\r\n` 收尾，而读回时是 `fgetc(f);  /* 行尾 \n */`
只跳**一个**字节。于是紧接着的 `fread(nt)` 把那个 `\n` 当成译文的第一个字节读进去，同时
把译文最后一个字节挤掉。丢掉的半截汉字/字母被 UTF-8 解码器补成替换符，`esc_html()` 再把
开头的 `\n` 换成 4 个字符的 `<br>` —— 净效果就是每段 +4（末尾是整字节 ASCII 时 +3，
因为不产生替换符）。页面上看到的是：**缓存命中的译文开头多一行空行，末尾少一个字**。

这类错误只在"读"一侧，磁盘上的文件是好的，所以**不用删缓存**：修好读取后同一份文件直接读对。

修法：新增 `skip_eol()`，从当前位置一直吃到 `\n` 为止（`\r\n` / `\n` / `\r` 都兼容），
两条记录的分隔处都用它替换 `fgetc(f)`。

体积不变：x64 734,208 / x86 768,000。

**Win7 x64 实测确认（build 7601）**：删掉缓存文件从零跑一轮 → 10 段全部走网络、
`用时 3854 ms`、`新建缓存文件`；紧接着第二轮 10 段全部命中、`用时 0 ms`、零 `[M] ----`。
两轮 `[A] seg` 字数逐段一致（40/64/24/55/5/7/13/29/42/16），确认读回不再吃字。

**Win10 x64 实测确认（build 19045）**：`Mode=0` 在 INI 里被自动升为 3，`TLSv1.2 /
TLS-ECDHE-RSA-WITH-AES-128-GCM-SHA256` 握手 484 ms，带票据的后续连接 203 / 218 ms，
9 次 `复用空闲连接`，`job done ok=10/10 用时 3562 ms`，写回 10/10。

两个系统走的是同一条代码路径，没有出现任何分叉行为：Win7 7601 与 Win10 19045 都是
TLSv1.2 + ECDHE-RSA-AES128-GCM-SHA256、同样的握手耗时量级（484~499 ms / 203~218 ms）、
同样 3 槽复用、同样 10/10 写入。也就是说 `KEEP_LEGACY_NET=0` 之后，系统版本对网络层
已经完全无影响。

## v20.7：命中缓存不再重复追加（缓存文件只增有用的行）

v20.6 之后日志确认缓存生效：

```
[K] 读本地缓存 ...: 10 条可用
[S] 命中缓存(93字) ...
[T] job done ok=10/10 用时 0 ms, 其中 10 段直接用本地缓存(没走网络)
```

通篇没有一个 `[M] ----`，真正零网络请求。但看代码路径能发现一件事：`par_seg()` 里只要
`tr_text()` 返回成功就 `dc_append()`，而这个"成功"包含**命中缓存**。也就是说同一段文字
每翻一次，磁盘缓存里就多一份一模一样的记录——第一次 10 条，第二次 20 条，第三次 30 条。
不致命（`dc_load()` 按 key 建表，后者覆盖前者），但文件白胖、`dc_load` 白解析。

改法：`translate.c` 新增 `cache_has(src, dst, in)`（内部就是 `cache_get_copy()` 取 4 个字符，
只为问在不在）；`par_seg()` 先 `BOOL was = cache_has(...)`，**只有 `!was` 才 `dc_append()`**；
撞限流后的串行兜底路径同样加这个判断。并发下两线程同时翻同一段会各写一条（同秒内的重复），
不值得为它加锁，忽略。

顺手把那条日志改诚实：`[T] 并行翻译: 最多 3 条连接, 共 N 段`——全命中缓存时实际一条连接都没建。

体积不变：x64 734,208 / x86 768,000。

## v20.6：缓存表头只写一次（`ftell` 在 `"ab"` 上不靠谱）

v20.5 之后缓存终于写成功了，但日志里出现 10 次 `[K] 新建缓存文件`：

```
[T] 汇总完成 40 字, 写缓存
[K] 新建缓存文件: C:\...\eng-addin.zh-CN.chmtrans.txt
...（后面每段都来一次）
```

`dc_append()` 用 `_wfopen(p, "ab")` 打开后拿 `ftell(f)` 判断是不是空文件。追加模式下文件指针
还没定位到末尾，Pelles C 这时 `ftell` 返回 0，于是**每追加一条都当成新文件**，表头
`#ChmTrans-Cache v1` 被重复写了 10 遍。表头本身无害（`dc_load()` 里 `if (line[0] == '#') continue;`
会跳过），但文件会莫名变胖，日志也在撒谎。

改法：先 `fseek(f, 0, SEEK_END)` 再 `ftell`，拿真实长度。顺手删掉并行改造后已无人使用的
`cache_get()`（留着 `-Wall` 会报 unused）。

已经生成的旧缓存文件不用删，重复表头会被跳过；想要干净就删掉那个 `.chmtrans.txt` 重翻一次。

## v20.5：修 %20 路径（磁盘缓存一直没生效）+ job 耗时入日志

并行版日志里除了提速，还有两条"明明成功了却在报错"的线索：

```
[K] 还没有本地缓存文件(第一次翻这本书): C:\Users\dt\Desktop\bh-ChmTrans-注入版%20(1)\prebuilt\eng-addin.zh-CN.chmtrans.txt
[K] 缓存文件写不开(目录只读?): C:\...\bh-ChmTrans-注入版%20(1)\prebuilt\eng-addin.zh-CN.chmtrans.txt
```

目录名是 `bh-ChmTrans-注入版 (1)`，带空格。IHTMLDocument2 给的页 URL 是**转义过**的，
空格变成 `%20`，`chm_from_url()` 又原样拿它当文件路径，于是写的是一个不存在的目录 ——
不是只读，是路径里有字面量 `%20`。后果是磁盘缓存从落地那天起就没真正写过一次，
每次打开都"第一次翻这本书"。

改法：`chm_from_url()` 里加 `pct_decode_w()` —— 先宽转 UTF-8，按字节解 `%XX`，
再转回宽串（中文名会是 `%E4%B8%AD` 这种 UTF-8 转义，必须按字节解），顺手把 URL 的
`/` 换成 `\`。修完之后同一本书第二次点翻译应该看到：

```
[K] 本地缓存命中 N 条, 文件: C:\...\eng-addin.zh-CN.chmtrans.txt
[T] job done ok=10/10 用时 320 ms, 其中 10 段直接用本地缓存(没走网络)
```

顺带把 `job done` 加上总耗时：`用时 N ms`，以后 A/B 不用再自己掐表。

## v20.4：3 条连接并行翻译，撞限流自动降串行

到 v20.3 为止，一条连接上串行发段：每段 0.7–2.1 秒全是在等对端往返，连接再复用也压不掉。
这版把等待叠起来：

- **3 个工作线程 + 共享游标**：谁空了谁取下一条段号，互不相干；`dc_append`（磁盘缓存追加）
  和内存缓存访问各自加锁，缓存读取改成"锁内拷贝"，不再把指针递出去给别的线程 free。
- **连接池扩到 3 槽**：`KA_SLOTS` 与 `PAR_N` 对齐，每个线程握一次手之后一直复用自己那条，
  池满时才关。过期的连接在锁外关闭（`close_notify` 可能要等 IO 超时，不能在锁里做）。
- **限流止损**：任一线程遇到 HTTP 429 或 `MYMEMORY WARNING`（额度用尽/超长/邮箱无效），
  置 `g_net_throttled`；其余线程把手头这一段干完就不再取新活，主线程接手剩下的段改成
  串行、每段间隔 400 ms。日志明确写：

```
[T] 并行翻译: 3 条连接, 共 10 段
[T] seg 4 failed: 接口限流或额度用尽(不是代码问题): MYMEMORY WARNING: ...
[T] 撞上限流/额度, 停止并发: 手头这段干完后, 余下改串行(间隔 400ms)
[T] 剩余 6 段改串行发送(每段间隔 400ms)
```

最坏情况只是退回串行，不会把整本书翻成一片 "TOO MANY REQUESTS"。

- **账**：3 条连接后墙钟时间大致除以 3（10 段自检从约 15 秒降到 5 秒量级），
  前提是对端不先掐额度——MyMemory 免费额度按 IP 算，一天 5000 字左右，
  一份 300 段的技术文档很容易撞上，真撞了就按上面那条路降速，不会崩也不会写脏页面。

## v20.3：Win7 跑通后的三处小修（日志 IO、乱码行、额度提示）

Win7 上 v20.2 通过，`复用空闲连接` 从第 2 段起就生效、握手只发生一次。剩下的时间几乎全是对端的
往返（MyMemory 每段 0.7–2.1 秒），本地能省的只有三处：

- **日志句柄常驻**：以前每写一行都 `CreateFileW + GetFileSize + SetFilePointer + WriteFile +
  CloseHandle`，五个系统调用全在锁里。翻 300 段、每段 6–8 行 = 2000 多次开关文件，机关机器的
  杀毒软件对每次 `CreateFile` 都要插一脚，单这一项就能吃掉好几秒（还会拖慢翻译本身，因为写日志和
  发请求是同一个工作线程）。现在进程内只开一次，之后纯 `WriteFile`，`DLL_PROCESS_DETACH` 里
  `log_close()` 收掉；超过 512KB 的重开逻辑保留。
- **`[M] 请求:` 那行乱码**：原来写的是 `%s %S (Host=%S)%ls`。Pelles C 的 `vswprintf` 里 `%s` 要的是
  宽串，给 `char*` 进去就按宽串读，日志变成 `䕇T潃瑮湥⵴祔数…`。现在路径和 Host 先 `u82wc()` 转成
  宽串，全用 `%ls`，输出恢复成 `[M] 请求: GET /get?q=… (Host=api.mymemory.translated.net)`。
- **额度/限流提示**：MyMemory 的额度用尽不是 HTTP 错误码，而是在 `translatedText` 里塞一句
  `MYMEMORY WARNING: YOU USED ALL AVAILABLE FREE TRANSLATIONS FOR TODAY`。以前这条会当成译文
  写进页面，现在先认 `MYMEMORY WARNING` / `ALL AVAILABLE FREE TRANSLATIONS` / `QUERY LENGTH LIMIT` /
  `INVALID EMAIL` / `responseStatus:429`，命中就转成明确的失败原因，不进页面、不落缓存。

## v20.2：mbedTLS 通道三处提速（CA/DRBG 复用、连接复用、会话恢复）

v20.1 能连了，但**每翻一段就重来一遍**：解析 113 张根证书 → TCP → 完整握手 → 收完等对端关连接。
一份 300 段的 CHM 就是 300 次握手，每段 1.6–2.4 秒，其中一大半时间花在重复的准备工作上。这版只改
`tlshttp.c`，对外接口、日志格式、`Mode` 语义、`KEEP_LEGACY_NET` 回滚路径全都不动。

**一、进程级只做一次**

- CA 链（`cacert_pem.c` 里 189,471 字节 / 113 张）在第一次发请求时解析一次，之后所有连接共用同一个
  只读 `mbedtls_x509_crt`；`mbedtls_ssl_config`、`entropy` 同样只建一份。
- 每个连接仍然单独持有自己的 `ctr_drbg`（mbedTLS 的 DRBG 不是线程安全的，多个翻译线程共用一个会
  把随机数状态搅乱）。只在 `ctr_drbg_seed` 那一下加锁借共享熵源——很短，几个毫秒。
- 日志只出现一次：`[M] 内置根证书: 113 张, 189471 字节, 55 块`、`[M] mbedTLS 全局初始化完成`。

**二、连接复用（keep-alive）**

- 收响应从"读到对端关连接为止"改成"**按 `Content-Length` / `chunked` 判定收全就停**"，这样才能把连接
  留着给下一段用；请求头相应改成 `Connection: keep-alive`。
- 同一 `host:port` 的空闲连接进池（一个槽位，空闲 `KA_IDLE` = 45 秒后丢弃，`tlshttp.c` 顶部可改）。
  下一段翻译直接在这条连接上发第二个请求，TCP 和握手全省。
- 服务端悄悄关掉空闲连接是常态，所以复用失败会自动**换新连接重试一次**，日志写
  `[M] 老连接已失效(...), 换新连接重试`，不会把它当成翻译失败。
- 正文按 `Content-Length` 切之后要较真：少一个字节就报 `正文不完整(n/m 字节)`，绝不把半截 JSON 交给上层。

**三、会话恢复（session ticket）**

- `config.h` 打开 `MBEDTLS_SSL_SESSION_TICKETS`（客户端这一侧不需要编 `ssl_ticket.c`，那是服务端的票据
  密钥管理，源文件清单仍是 39 个）。
- 握手成功后 `mbedtls_ssl_get_session()` 存一份（只留一套，够用），新建连接时先
  `mbedtls_ssl_set_session()`；命中就省掉证书链校验那一轮往返。
- 2.28 的公开头里没有 `session_reused()`，所以不去猜"到底恢复成功没"，而是直接打**握手耗时**：

```
[M] 带了上次的会话票据, 尝试恢复会话
[M] TLS 握手开始, 目标主机 api.mymemory.translated.net
[M] TLS 已建立: TLSv1.2 / TLS-ECDHE-RSA-WITH-AES-128-GCM-SHA256
[M] 握手耗时 118 ms (带票据)
```

同一台机器上 `握手耗时` 从 300–600 ms 掉到 100 ms 上下，说明票据生效了；若一直是大数，看是不是服务器
没发新票据（部分 CDN 只对支持 OCSP staple 的客户端发）。

**v20.2 第一版的崩溃（已修）**

注入成功、日志打完 `连接复用: 空闲 45 秒内复用… 会话恢复: 已开启` 后 hh.exe 立刻退出，
故障模块 `ntdll.dll`、异常码 `0xC0000005`。原因是 `tls_env_report()` 在"还没发过任何请求"
时就去 `EnterCriticalSection(&G.lk)`：那把锁是懒初始化的，那一刻内存全 0，`RtlEnterCriticalSection`
直接访问违例。v20.1 这一行没有锁，是我加锁时漏了这个入口。
修法：锁的每一处使用都先过 `g_lock_ready()`（`lock_state == 2` 才真进临界区），
`tls_env_report()` 在未初始化时改打 `累计: 还没发过请求(0 次)`。

**v20.2 第二版的 `-0x7400`（已修）**

崩溃修好后握手全挂：`TLS 握手失败 err=-29696(0x7400) SSL - No RNG was provided to the SSL module`，
每一段都是 250~300 ms 就死。原因是改成进程级共享 `ssl_config` 后，忘了给共享 conf 装随机数源
（v20.1 是每连接 `mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &conn->drbg)`，一并进共享
conf 就把这句带丢了）。

改法：DRBG 收回进程级一份（`G.drbg`），给 conf 装一个加锁的包装 `g_rng()`——
`p_rng` 只能是全局指针，并发时靠 `G.lk` 串行化，既满足"RNG 一份"又不会让两个线程搅乱内部状态。
连接对象里不再有 DRBG，`conn_free` 也不再 free 它。

**怎么确认提速了**

| 日志行 | 含义 |
|---|---|
| `[M] mbedTLS 全局初始化完成` | 只在进程内第一次请求时出现一次 |
| `[M] 复用空闲连接 ...` | 这一段没握手，直接发了请求 |
| `[M] 连接已放回池` | 上一条连接收干净了，留给下一段 |
| `[M] 带票据` / `握手耗时 n ms` | 恢复尝试与真实握手成本 |
| `[M] 累计: 握手 n 次, 会话恢复尝试 n 次, 连接复用 n 次` | 自检/中途点「测试(&Z)」时打的总账 |

预期：一份 300 段的文档，握手次数从 300 掉到个位数（每次空闲超时或失败才重建），首段之后基本不再有
`TLS 握手开始`。

体积：`734,208(x64) / 768,000(x86)`（比 v20.1 略小，老代码裁干净后多出的票据逻辑没抵上省下的部分）。

## v20.1：Win7 实测通过 + 老网络层裁掉

Win7 x64 上第一次真机跑通 Mode=3：

```
[M] TCP 已连接 api.mymemory.translated.net:443 (63.188.107.48)
[M] TLS 已建立: TLSv1.2 / TLS-ECDHE-RSA-WITH-AES-128-GCM-SHA256
[M] HTTP 状态 200 / 正文 1773 字节 (Content-Length 模式)
```

同一台机器上 `[H] 1.直连+正常校验: 错误码 590615`、`12157`、`12175` 全都在，说明
失败原因就是系统 Schannel，不是网络、不是代理、不是证书。

这一版做的事：

- **POST 也搬进 mbedTLS**：`tls_http_req(url, post, hdr, …)` 支持正文 + `Content-Length`，
  301/302/303 后按标准降级成 GET，307/308 保留方法与正文。AI 接口因此也能走这条通道。
- **老网络层整体裁掉**：`common.h` 顶部 `KEEP_LEGACY_NET`，默认 `0`。=0 时
  `translate.c` 里 WinHTTP 三级 / WinINet 三级 / http 降级 / 协议位探测 / 注册表读取
  整段被 `#if` 挡掉（代码一行没删），同位置给一个同名 `http_do()` 转调 `tls_http_req()`，
  调用点与日志格式零改动；`config.c` 顺手把 `Mode=0` 自动升成 `3`，老 INI 不会失效。
- **证书主体能打出来了**：mbedTLS 的 `config.h` 补 `MBEDTLS_SSL_KEEP_PEER_CERTIFICATE`
  （2.28 默认不保留对端证书，之前日志里 `服务器证书主体: ?` 就是这个原因）。
- `KEEP_LEGACY_NET=1` 可一键回滚到七级降级，两种取值都做过 x64/x86 编译验证、`-Wall` 无警告。

体积（同样是 zig 交叉链接，x64 / x86）：

```
v19.4   309,248 / 353,792
v20     747,008 / 779,264      ← 加 mbedTLS + 内置根证书
v20.1   732,672 / 766,976      ← 再裁掉老网络层
```

## v20：Mode=3 —— mbedTLS 直连，不再依赖系统 TLS

Win7 的失败原因已经查到底了：`590615 = 0x00090317` 是 Schannel 的原始错误，
Win7 既没有 ECDSA 证书套件，也没有 CHACHA20，补丁补不出来。既然补不出来，就把
TLS 整段搬进 DLL。

```
Mode=0  hh.exe ──> WinHTTP/WinINet ──> Schannel ──> api.mymemory...   (系统栈, 七级降级)
Mode=3  hh.exe ──> tlshttp.c ──> mbedTLS 2.28.8 ──> api.mymemory...   (自带 TLS, 一条路)
```

新增文件：

- `tlshttp.c` —— DNS(`getaddrinfo`) + 非阻塞 connect + mbedTLS 握手 + 手写 HTTP/1.1 GET，
  响应剥头、解 `chunked`、跟 301/302/307/308，最多 3 跳；代理不支持（直连，日志会提示）。
- `tls/mbedtls/` —— mbedTLS 2.28.8 的 39 个源文件 + 裁剪过的 `config.h`（原版留作 `config.h.orig`）。
- `cacert_pem.c` —— 内置 Mozilla 根证书包（2026-12-16，113 张），分 55 块存放，运行期拼回一整块解析。
- `pem2c.c` —— 证书包转 C 源的小工具，换 CA 时重跑一次即可。
- `tls/说明.txt` —— 源文件清单、Pelles C 工程怎么填、根证书三级加载、实测体积、排错。

接线：

- `translate.c` 加 `net_get()` 分发：`g_cfg.mode == 3` 走 `tls_http_get()`，否则仍走原 `http_do()` 七级降级。
- `config.c` 允许 `Mode=3`；设置窗"翻译通道"下拉框加了第三项「在线接口 + mbedTLS 直连」。
- `common.h` 声明 `tls_http_get()` / `tls_env_report()`；`Mode` 字段注释补了 3 的含义。
- `tlshttp_get` 的 `[M]` 日志段把「Winsock 版本 / 内置证书张数 / TLS 版本与套件名 /
  服务器证书主体 / HTTP 状态」全打出来，A/B 时一眼能看出走的哪条路。

实测（x64、`zig cc` 交叉编译验证源码依赖完整）：

```
v19.4  ChmTransDll64.dll   309,248 字节
v20    ChmTransDll64.dll   747,008 字节     (+437 KB: mbedTLS + 根证书)
```

限制：Mode=3 只做 GET（AI 接口仍走系统栈），不支持代理隧道，响应上限 4 MB。
`Mode=0` 的老代码全保留，随时可以切回去对照。

## v19.4：Win7 绕行 —— relay/ChmTransRelay.exe

Win7 日志的证据链：

```
[E] Windows 6.1 build 7601, 进程 64 位
[E] 协议位 TLS1.2 0x0800: 可用          ← KB3140245 已经装好, 协议位没问题
[H] 安全协议已设为 0x00000800
[H] 1.直连+正常校验: 发送请求失败, 错误码 590615
```

`590615 = 0x00090317` 是 Schannel(SSPI) 的原始错误码，WinHTTP 连 `12xxx` 都翻译不出来，
说明握手在「挑密码套件 / 验证书」这一步就断了。原因是 Win7 的 Schannel：

- 不支持 **ECDSA 证书**（微软文档：ECDSA 套件从 Windows 8 / Server 2012 才有）；
- 不支持 **ECDHE-RSA-AES-GCM**、**CHACHA20-POLY1305**；
- 只认 `TLS_RSA_WITH_AES_*_CBC_SHA*` 和一部分 `ECDHE_RSA_AES_CBC`。

而现在的接口基本都只发 ECDSA 证书、只给 GCM/CHACHA 套件 —— 这是系统天花板，补丁补不出来。

**解法：把 TLS 那段活儿挪走。**

```
Win7 hh.exe ──明文 http──> ChmTransRelay.exe (Win10/11) ──https──> api.mymemory...
```

`relay/relay.c`（~260 行，WinHTTP + Winsock）编译成 `relay/ChmTransRelay.exe`（x64）和
`ChmTransRelay32.exe`（x86），默认监听 `0.0.0.0:8637`，把 `GET /xxx` 原样转发到
`https://api.mymemory.translated.net/xxx`，响应一字不改地返回，并写 `ChmTransRelay.log`。

Win7 侧只改一行：

```ini
OnlineUrl=http://<Win10的IP>:8637/get?q={text}&langpair={from}|{to}
```

DLL 一行没动：`http://` 的地址本来就支持（`[H] 目标: http://...` → 第 1 级直连直接成功），
译文照旧落盘缓存。详细步骤与防火墙命令见 `relay/说明.txt`。

## v19：Win7 诊断、日志开关、译文落盘缓存

**一、把"为什么 Win7 不通"变成日志里能直接读到的事实**

启动即打印 `[E]` 段：

```
[E] ==================== 运行环境 ====================
[E] Windows 6.1 build 7601, 进程 32 位, pid=1234 tid=5678
[E] WinHttp DefaultSecureProtocols 未设置(Win7 上等于只有 TLS1.0, 必须补 0xA00)
[E] 协议位 TLS1.3 0x2000: 不支持
[E] 协议位 TLS1.2 0x0800: 可用
...
[E] 这是 Win7/2008R2: 想连现在的 HTTPS 站点必须 KB3140245 + DefaultSecureProtocols=0xA00 + 更新根证书
```

- `set_prot` 现在只挑**实测可用**的协议位组合，Win7 上不会再先撞一次 `0x2000` 刷出 `87`；
- WinINet 通道补 `InternetSetOption(INTERNET_OPTION_SECURE_PROTOCOLS)`，因为 IE 里勾了
  "使用 TLS 1.2" 不一定带进进程默认；
- `12175` 的错误文字里直接写清 Win7 的三步补救，不用再猜；
- INI 加 `Proxy=host:port`，手填代理优先于系统/IE 的那一坨例外列表。

**二、日志开关**

设置窗底部新增复选框「输出调试日志 (ChmTransDll.log)」：

- INI 里没有 `LogOn` 时（首次运行）默认**勾选**；
- 取消勾选 → 保存后立刻生效，`logw` 直接 return，连一行都不写；
- 下次启动按 INI 的 `LogOn` 决定，状态不会自己跑回去。

**三、译文落盘缓存（重点）**

译文存在 **CHM 旁边**：

```
D:\Docs\PellesC.chm
D:\Docs\PellesC.zh-CN.chmtrans.txt      ← 缓存
```

格式是纯文本、字段带字节长度，正文里有换行/引号也不会坏：

```
#ChmTrans-Cache v1
#src=en dst=zh-CN
40|29
An add-in module is built like a DLL file...
加载项模块的构建方式与 DLL 文件类似...
```

流程：点「翻译」或「原/译」→ 从文档 URL（`mk:@MSITStore:...`）解析出 `.chm` 路径 →
`dc_load()` 把磁盘缓存灌进内存缓存 → 每段 `tr_text` 先查缓存，**命中就不发网络**，
只把没译过的段落发出去 → 新译好的段落 `dc_append()` 追加写盘。

日志里 `[K]` 段给你全部证据：页面 URL、CHM 路径、缓存文件路径、读到几条、命中几条，
`[T] job done ok=10/10, 其中 7 段直接用本地缓存(没走网络)` 一眼看出省了多少请求。

设置里的「清除缓存」现在连磁盘文件一起删。

## v18：加"测试(&Z)"按钮 + 竖线

网络这条路一直黑着，靠猜没意义，所以先给它装个仪表：

- **界面**：三个功能按钮后面插一条 `BTNS_SEP` 竖线，再放「测试(&Z)」。图标取
  `hhctrl.ocx` 位图 `#512/#513` 的第 18 格（0 起），就是那个带问号的地球，
  普通态 `#512` 灰度、悬停态 `#513` 亮色，和另外三个按钮走同一套切图/同步逻辑。
  INI 里 `IconTest=18`。
- **动作**：点击 → 起一个临时线程，用 `Hello world <GetTickCount()>`（带时间戳，
  保证不命中缓存）走 `tr_text` 完整通道，也就是和正式翻译**一模一样**的七级尝试、
  同一份代理设置、同一套 JSON 取值。跑完 `PostMessage(WM_TR_TESTMSG)` 回界面线程
  弹窗，绝不占界面线程。
- **弹窗四类结果**：
  1. 网络通 + 翻译成功 → 显示原文、译文、耗时；
  2. 请求通但译文空 → 说明 JSON 字段名对不上，去改「返回字段」；
  3. 请求失败 → 显示 WinHTTP/WinINet 错误码 + 中文解释；
  4. 地址为空 → 提示先去设置里填。
- **日志**：整段自检包在 `[TEST] ===== 自检开始/结束 =====` 之间，
  里面分「通道/地址」「试译文本」「tr_text 返回 ok= 耗时」「译文」「错误」几行，
  出问题只要捞 `[TEST]` 这几行就够。
- **顺手修的坑**：翻译缓存原来无锁，自检线程和翻译线程同时读写会 `free` 到别人
  正在用的串，现在加了临界区（`cache_lock/unlock`）。


## v17：TLS 位没生效 + WinHTTP 不走 IE 代理

v16 的日志其实是两条独立线索：

```
[H] 设置 TLS 协议失败, 错误码 87 (继续用系统默认)
[H] 第1级(强制 TLS1.2+): 发送请求失败, 错误码 12175
[H] 第3级(降级 http): 接收响应失败, 错误码 12175
```

**线索一：错误码 87 = ERROR_INVALID_PARAMETER。** 我上一版一次把
`TLS1.2|TLS1.3` 设进去，而 Windows 10 的 WinHTTP 不认识 TLS1.3 的位（0x2000），
整条 `WinHttpSetOption` 直接被打回，于是**协议位一次都没生效**，后面照样用系统默认
（这台机器的默认里没有 TLS1.2）——所以第 1 级和第 2 级的"强制 TLS1.2"从来没生效过。
同理 `SECURITY_FLAGS=0x3B80` 里带了未定义的位，也是 87，放宽校验也没生效。

**线索二：连 http 降级都报 12175。** 明文 http 不可能出 TLS 错误——因为
`api.mymemory.translated.net` 对 http 回 301 跳 https，WinHTTP 默认跟过去，
又在 TLS 上死了，报错就落到 `WinHttpReceiveResponse`。

真正的病根最可能是：**WinHTTP 默认只读 `HKLM\...\WinHttp` 里的静态代理，
不用 IE/系统里那个代理**（很多机器上是 Clash / V2Ray 之类）。浏览器能过，
注入到 hh.exe 里的 WinHTTP 直连，TLS 被中间设备重置 → 满屏 12175。

### 改法

1. **协议位逐级降**：`TLS1.2+1.3` → `仅TLS1.2` → `TLS1.0/1.1/1.2`，哪个被接受用哪个，
   并把 `WinHttpQueryOption` 读回来的"实际生效位"打出来。全被拒才退回系统默认。
2. **放宽校验逐级试**：`0x3300` → `0x3100` → `0x3000` → `0x1000` → `0x100`。
3. **把 IE 代理取出来显式用**：`WinHttpGetIEProxyConfigForCurrentUser()` 打印
   自动检测/地址/例外/自动配置脚本，剥掉 `http=` 前缀后作为 `NAMED_PROXY` 再试。
4. **加 WinINet 通道兜底**：WinINet 读的就是 IE 那套代理 + Schannel 设置，浏览器能通
   它一般也能通。GET/POST 都支持，还能带 `IGNORE_CERT_CN/DATE` 重试一次。
5. 每一级一条日志，编号固定：

```
[H] IE 代理: 自动检测=0 地址=http=127.0.0.1:7890;https=127.0.0.1:7890 例外=(无) 自动配置脚本=(无)
[H] 采用代理: 127.0.0.1:7890
[H] 安全协议已设为 0x00000800, 实际生效 0x00000800 (0x800=TLS1.2 0x2000=TLS1.3)
[H] 目标: https://api.mymemory.translated.net/get?q=...
[H] 1.直连+正常校验: 发送请求失败, 错误码 12175 (...) (err=12175)
[H] 2.直连+放宽校验: ... (err=12175)
[H] 3.走代理 127.0.0.1:7890 + 正常校验: 成功            ← 到这里通了
[H] HTTP 200, 512 字节
```

尝试顺序（每次请求都走一遍，成功即止）：

| # | 通道 | 校验 |
|---|---|---|
| 1 | WinHTTP 直连 | 正常 |
| 2 | WinHTTP 直连 | 放宽 |
| 3 | WinHTTP 走 IE 代理 | 正常 |
| 4 | WinHTTP 走 IE 代理 | 放宽 |
| 5 | WinINet（IE 设置） | 正常 |
| 6 | WinINet（IE 设置） | 放宽（忽略 CN/日期） |
| 7 | http 降级 | 只为把状态码记进日志 |

> 注：mingw 的 `wininet.h` 与 `winhttp.h` 不能同时 include（`INTERNET_SCHEME_*`
> 一个是枚举一个是宏，`URL_COMPONENTS` 两份 typedef）。所以 WinINet 那六个函数
> 是自己声明 + 自己定义常量的（translate.c 里的 "mini WinINet" 段）。

## v16：12175 —— 卡在 TLS/证书这一层

v15 的日志说明"整个骨架已经通了"：

```
[D] collect nseg=10
[Q] 待译(93字): This help describes the add-in API for the Pelles C ...
[Q] GET https://api.mymemory.translated.net/get?q=...&langpair=en|zh-CN
[T] seg 0 failed: 发送请求失败, 错误码 12175
...
[T] job done ok=0/10
[A] act_apply nseg=10
[A] apply 开始 tid=8108 nseg=10 (窗口线程)   ← 不再崩了
[A] apply 完成 插入=0/10                      ← 没译文, 全部跳过
```

`12175 = ERROR_WINHTTP_SECURE_FAILURE`：TLS 握手或证书校验没过。骨架（取文档、
切段、写回、线程归属）都已经正常，只剩网络这一层。这里把 WinHTTP 请求改成
**三级尝试**，每一级都写日志，失败也知道卡在哪一级：

| 级别 | 做法 | 说明 |
|---|---|---|
| 第 1 级 | `WINHTTP_OPTION_SECURE_PROTOCOLS = TLS1.2｜TLS1.3` | 老进程（hh.exe）默认协议位可能只有 TLS1.0，现在强制拉高 |
| 第 2 级 | 同上 + `WINHTTP_OPTION_SECURITY_FLAGS` 放宽校验 | 忽略 未知CA/CN不符/过期/吊销/用途不符（代理或安全软件换证书的场景） |
| 第 3 级 | `https://` 降级为 `http://` 再试 | TLS 在本进程里彻底不可用时的兜底 |

另外挂了 `WINHTTP_CALLBACK_FLAG_SECURE_FAILURE` 回调，把 WinHTTP 给的失败位直接写日志：

```
[H] 目标: https://api.mymemory.translated.net/get?q=...
[H] 生效的安全协议位=0x00002800 (0x800=TLS1.2 0x2000=TLS1.3)
[H] SECURE_FAILURE 标志=0x00000200 (1=吊销检查 2=CA未知 4=CN不符 8=日期无效 16=用途不符 32=已吊销)
[H] 第1级(强制 TLS1.2+): 发送请求失败, 错误码 12175 (TLS/证书校验失败(SECURE_FAILURE)) (err=12175)
[H] 第2级(放宽证书校验): HTTP 200 ... 
```

错误码都配了一句中文：12175 证书/TLS、12157 SSL 通道、12007 域名解析、
12029 连接被拦、12002 超时、12169 证书无效。

### 顺手补齐的排查日志

- `[C] INI=...` / `[C] 配置: Mode= Src= Dst= ApplyMode= OutKey=` / `[C] 接口: ...`
  —— 先确认用的到底是哪个 INI、哪个接口、哪种语言对。
- `[D] <p> 4 段 (累计 4)` —— 每一类标签收集到多少段，能看出切分是否合理。
- `[T] 切块: 总长 126 字, 单块上限 400` / `[S] 命中缓存` / `[T] 汇总完成 24 字`
- `[S] 命中字段 "translatedText": 本帮助描述...` —— JSON 取值命中或失败一目了然。
- `[A] seg n/N tag=P pos=afterEnd 文本=42字` + `hr=0x00000000` —— 写回逐段结果。

## v15：写回崩溃的真正原因 —— 在错误的线程上碰了 DOM

v14 的取证日志把话说清楚了：

```
[A] attach ... 
[D] ... HTMLOBJ ok == 成功
[T] job done ok=10/10
[A] act_apply nseg=10
[A] apply start n=10
[X] 未处理异常 code=0xC0000005 addr=00007FFF02392615 (mshtml.dll+0x362615) tid=16436
```

`tid=16436` 就是注入时打印的 `tid`，也就是**我们自己的工作线程**。也就是说：mshtml 用的是
自由线程 marshal，调用是在"发起线程"上直接跑 mshtml 代码的，于是 mshtml 那套
"文档属于创建它的线程"的内部状态全都不在这个线程上——第一条 `get_tagName` 就 AV。

对照：`dom_doc` / `dom_collect` 为什么一直是好的？因为它们是在**窗口线程**上跑的
（点按钮的 `WM_COMMAND` 由 hh 的界面线程派发到我们的子类化过程，`act_translate`
就在那个线程里执行）。只有 `act_apply` 是工作线程投递 `WM_TR_DONE` 之后、在注入线程
里执行的——正好是唯一会崩的一步。

### 修法

**DOM 一次都不从注入线程碰**，全部打包成 `WM_TR_DOM` 消息 `SendMessage` 给 `HH Parent`，
由它自己的窗口过程（也就是 hh 的界面线程）执行：

```c
SendMessageW(a->hh, WM_TR_DOM, DOM_OP_APPLY, (LPARAM)&req);   /* 在窗口线程里跑 */
```

- `dom.c` 内部拆成 `dom_apply_ui / dom_remove_ui / dom_alive_ui / dom_reset_ui`
  （只能在窗口线程调用），外面再包一层 `dom_apply / dom_remove / dom_still_alive /
  dom_reset`：判断当前线程，已经在窗口线程就直接调用，否则 `SendMessage` 过去。
  这样调用方（dll.c）完全不用关心线程。
- 写回前先用 `parentNode` 探一下元素还在不在树上，页面切换过的旧节点直接跳过。
- 元素标签名在**收集阶段**就记进 `Seg.tag`，写回时不再回问 mshtml
  （v14 那条压死骆驼的 `get_tagName` 就是这么来的）。
- `attach_del` 里，窗口已经销毁时不再去 Release / 碰 DOM —— 文档都跟着死了，
  再去放引用只会再崩一次。
- `logw` 加了临界区 + `FILE_SHARE_WRITE`：现在界面线程和工作线程都会写日志。

### 新增排查日志

按你的要求，切分后的原文、请求、响应、译文都进日志：

```
[Q] 待译(37字): This help describes the add-in API for the Pelles C Integrated...
[Q] GET https://api.mymemory.translated.net/get?q=This%20help%20describes...
[R] {"responseData":{"translatedText":"本帮助描述 Pelles C 集成..."},...}
[S] 本块译文(24字): 本帮助描述 Pelles C 集成开发环境的加载项 API。
```

- `[Q]` 请求：待译原文 + 实际 URL（AI 模式是 URL + POST body）
- `[R]` 响应：接口原始返回，UTF-8 转成宽字符，截断到 1200 字节
- `[S]` 译文：本块解析出来的最终译文
- `[A] seg n/N tag=P pos=afterEnd 文本=42字` / `hr=0x00000000`：写回每一步

## v14：译文写回时进程无声退出

现象：日志里 `[D] collect nseg=10` → `[T] job done ok=10/10`，然后 hh.exe 直接没了，
没弹窗、没错误，页面上也没出现译文；按钮上的进度数字停在 `10/10`。

日志停在 `job done` 之后一行都没有，说明死点就在 `act_finish → act_apply → dom_apply`
这一段（genuine 的插入动作里）。这一版先做成"能查出死在哪个调用"，同时把最可疑的
一处写法改掉：

1. **崩溃取证**：工作线程里 `SetUnhandledExceptionFilter`，异常时写
   `[X] 未处理异常 code=0x........ addr=... (模块+偏移) tid=...`，然后照样把异常丢给
   hh.exe 原来的过滤器。另外 `DllMain` 的 `DLL_PROCESS_DETACH` 也写一行
   `[X] DLL_PROCESS_DETACH`：
   - 崩溃（访问越界 / fail-fast）走不到 `DLL_PROCESS_DETACH` → 日志里没有这行
   - 被正常关窗/卸载才有这行
   一看就知道是崩的还是被关掉的。

2. **写前日志**：`dom_apply` 每段先写
   `[A] seg 3/10 tag=P pos=afterEnd 文本=42字`，调用完再写 `[A] seg 3 hr=0x00000000`。
   进程要是又直接没，日志最后一行就是"死在哪一段、什么标签、什么位置"。

3. **表格容器改插入位置**：`afterEnd` 往 `<tr>` 里插 `<div>` 是非法的，mshtml 会走解析器
   修正逻辑。`TD/TH/TR/TBODY/THEAD/TFOOT/TABLE/COLGROUP` 一律改成 `beforeEnd`
   （译文落在元素内部），块级元素仍是 `afterEnd`。

4. **新增 `ApplyMode`（INI）**：
   - `ApplyMode=0` 正常插进页面（默认）
   - `ApplyMode=1` **完全不动 DOM**，只把每段的原文/译文写进日志（`[P] seg n ...`），
     窗口保持原文不动。用它可以把"翻译链路"和"写回 DOM"彻底分开：跑一遍看 `[P]`
     行里的译文对不对，对 → 问题 100% 在写回；不对 → 是接口/解析的事。

5. 五个翻译单元（dll/dom/ui/translate/config）这一版**整体重编译**，避免混进旧 obj
   导致 `Attach` 结构体布局不一致（那种错误的表现恰好也是"跑到一半无声死掉"）。

## v13：取不到文档对象的正解 —— WM_HTML_GETOBJECT

日志里每条路都是 `WM_GETOBJECT lr=0` / `OFL=0x80004002`，原因不是 OBJID 写法，
而是**通用 `WM_GETOBJECT` 对 mshtml 不管用**：mshtml 只响应它自己注册的消息

```c
UINT msg = RegisterWindowMessageW(L"WM_HTML_GETOBJECT");   /* hhctrl/mshtml 注册的 */
DWORD_PTR lr = 0;
SendMessageTimeoutW(hwndIE, msg, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 2000, &lr);
if (lr)
    ObjectFromLresult((LRESULT)lr, IID_IHTMLDocument2, 0, (void **)&doc);
```

收到这条消息，mshtml 内部会 `LresultFromObject(IID_IHTMLDocument2, ...)` 把文档对象
marshal 出来，`ObjectFromLresult` 在同一进程的另一线程里反 marshal 就能拿到真的
`IHTMLDocument2`（要求当前线程 `CoInitializeEx` 过，dll.c 里已经是 STA）。

这条路径排在第一位（日志里标 `HTMLOBJ ok` / `WM_HTML lr=0`），
后面才是老的 `WM_GETOBJECT` + `AccessibleObjectFromWindow` 兜底。

顺带把失败诊断做了节流：同样的一段话 10 秒最多写一次日志，不再每拍刷屏。


## 布局：按钮紧跟原生按钮（最终方案，v12 恢复）

三个按钮插在原生「选项(O)」之后，左边紧跟、不插弹簧、不做右对齐。
工具条放不下时把它向右加宽（只增不减），属性由 `DockMode=0` 控制。

## v11（已回退，不采用）：三个按钮贴到工具条最右

工具条本身没有"右对齐"这个概念，按钮位置只由"插入顺序 + 各自宽度"决定。
所以插一个**宽度可变的弹簧分隔符**顶在三个按钮前面，把剩余空间全吃掉：

```
[隐藏][上一步][主页][选项] [分隔符][弹簧──────────────][翻译(&T)][原/译(&R)][设置(&S)]
```

每拍（以及收到 `WM_SIZE` / `WM_WINDOWPOSCHANGED` 时）重算：

```c
GetClientRect(tb, &cr);                  /* 工具条当前客户区宽度 */
total = 所有按钮宽度之和(跳过弹簧);
slack = cr.right - total - 2;            /* 剩下的全给弹簧 */
if (slack != a->spacerW) tb_set_spacer(a, idx, slack);
```

`tb_set_spacer()` 会先用 `TB_SETBUTTONINFO(dwMask=TBIF_SIZE|TBIF_BYINDEX, cx=w)`，
再 `TB_GETITEMRECT` 实测；量不到就退回"删掉重插一个 `BTNS_SEP`，把宽度写进 `iBitmap`"
（老版本 comctl32 认这个），并打日志说明用了哪条。

另外先 `tb_fit_width()` 把工具条拉到和父窗口客户区一样宽（只在 `DockMode=0` 时），
否则"最右端"其实是工具条自己的右端，不是窗口右边。工具条比父窗口窄的时候会打
`[TB] 工具条宽 a -> b (父客户区 c)`。

窗口拉窄到放不下时，`slack` 夹到 0，弹簧消失，三个按钮会被挤到控制区外（工具条不滚动），
这是预期行为——不比原生按钮优先。


## v10：用 #512（灰度）+ #513（亮色）两条位图，分别喂普通态和悬停态

`hhctrl.ocx` 里其实是三条同样的 42 格位图：

| 资源 | 内容 | CHM 什么时候用 |
|---|---|---|
| #512 | 灰度 | 默认态（工具条平时显示的那套） |
| #513 | 亮色 | 悬停态 |
| #108 | 彩色 | 旧方案，留着兜底 |

所以我们的按钮也照这个来：普通 image list 和 disabled 列表塞 #512 的格子，
**hot 列表塞 #513 的格子**，索引各自按需取：

```c
dib  = hhicon_cell(0, icoTrans, ...);   /* #512 灰度 -> 普通 + dis */
hdib = hhicon_cell(1, icoTrans, ...);   /* #513 亮色 -> hot */
```

三个按钮的序号（0 起，都指向 512/513 同一位置）：

```ini
IconTrans=5      ; 第6个
IconToggle=3     ; 第4个
IconSet=6        ; 第7个
```

按钮文字带助记符：`翻译(&T)` / `原/译(&R)` / `设置(&S)`，工具条会把 `&` 去掉、
给字母加下划线；进度显示（`3/8`）之后再恢复成 `原/译(&R)`。

因为文字变长了，`BTNS_AUTOSIZE` 又恢复回来（否则固定宽度会把 "(T)" 截掉），
高度仍由 `TB_SETBUTTONSIZE` 对齐原生按钮。


## v9：悬停黑底、按钮偏窄

**悬停变黑**：`iBitmap` 是"在**普通** image list 里追加到的索引"，而悬停时工具条去
**hot** 列表里取同一个索引。只要 hot 列表和普通列表不是一一对应（张数不同、尺寸不同，
或者它根本没同步更新），同一个数字在 hot 里就是另一张图、或者越界，画出来就是黑块。
v9 加了两道闸：

```c
n0 = ImageList_GetImageCount(il);
n1 = ImageList_GetImageCount(hot);
if (n1 != n0) hot = NULL;       /* 不同步就绝不往里加 */
```

同时把我们的图**从 DIB section 转成 DDB 再 AddMasked**（`dib_to_ddb`）：
DIB 里那 32 位 alpha 字节是给 GDI+ 看的，`ImageList_AddMasked` 碰到它容易
把整块当成不透明的黑；DDB 没这个概念，老老实实按色键做 mask，这是所有工具栏的常规路径。

**按钮偏窄**：之前带 `BTNS_AUTOSIZE`，宽度只按文字算，`TB_SETBUTTONWIDTH` 只是下限。
v9 把 `BTNS_AUTOSIZE` 去掉，改成固定 W×H（W/H 取原生「隐藏」按钮的 `TB_GETITEMRECT`），
`fsStyle = BTNS_BUTTON | BTNS_SHOWTEXT`，这样三个按钮和原生一样宽、一样高。

日志新增（照这三行看就行）：

```
[TB] list: 普通 42 张 16x16 | hot 42 张 16x16 | dis 42 张 16x16
[TB] 原生按钮尺寸 44x40
[TB] 我们的按钮0: x=.. w=44 h=40
```

`hot` 那行的张数/尺寸如果和普通不一致，就会出现 `hot 列表不同步... 不加`，
这种情况悬停时工具条会用普通图叠加高亮，不会再黑。


## v8：图标为什么变黑、按钮为什么太窄

**黑方块**：`hhicon_cell()` 里我把 `g_hhstrip` 选进了同一个内存 DC，等于把目标 DIB
换掉了，然后 `StretchBlt` 变成"自己 Blt 自己"，画出来就是一团黑。改成两个 DC
（src 选 strip、dst 选目标 DIB）后正常。

**宿主索引不一定对得上**：`IconFromHost=1` 时直接把 12/18/40 当宿主的 image list 索引用，
但宿主那份 list 的排列未必等于 #108 的格子顺序，实测 12 取到的是黑块、18/40 是空白。
所以默认改成 `IconFromHost=0`：从资源 #108 里按你核对过的序号切格子。

**按钮太窄**：`BTNS_AUTOSIZE` 的宽度只按文字算，而原生按钮是固定宽度。
现在先 `TB_GETITEMRECT(0)` 量一个原生按钮（隐藏），拿它的 W/H，然后

```c
TB_SETBUTTONWIDTH(tb, 0, MAKELONG(W, W));    /* 最小宽度 = 原生宽度 */
TB_SETBUTTONSIZE(tb, 0, MAKELONG(W, H));     /* 最小高度 = 原生高度 */
```

再 `TB_ADDBUTTONSW`，我们的按钮就是 W×H、图标在上文字在下，和原生一样。

**图标对照表**：每次挂载会往 DLL 目录写一张 `ChmTrans-icons.bmp`：
上排是宿主 image list 里每一张图 + 索引（最多 64），下排是 #108 的 42 格 + 索引。
打开它就能直接看出"哪个索引是哪张图"，不用再猜。
日志里还会打原生四个按钮的 `iBitmap`：

```
[TB] 原生按钮0 id=.. iBitmap=.. fsStyle=0x.... text=隐藏
[TB] #108 第 12 格 -> 16x16, 实心像素 71/256
```


## 图标：从内存里直接拿（v6，默认走这条）

CHM 窗口一打开，`hhctrl.ocx` 就已经 mapped 在目标进程里，42 张图也已经被它做成
`ToolbarWindow32` 的 image list——**根本不需要我们加载 ocx、也不需要切位图**：

```c
il  = (HIMAGELIST)SendMessageW(tb, TB_GETIMAGELIST, 0, 0);
n   = ImageList_GetImageCount(il);          /* 42 */
/* 我们三个按钮直接指过去 */
b[i].iBitmap = 12;  /* 翻译 */  18; /* 原/译 */  40; /* 设置 */
```

零拷贝、零缩放，尺寸天然等于当前 DPI，悬停用的就是原生那套 hot 图，不会有一圈粉边。
判定条件：`ImageList_GetImageCount(il) >= 42` 且索引 < 42，否则退回下一步。

需要"自己拿一张内存位图"时（比如要改色、灰化、拼到别处），可以：

```c
IMAGEINFO ii;
ImageList_GetImageInfo(il, 12, &ii);        /* ii.hbmImage / ii.hbmMask / ii.rcImage */
HBITMAP cp = (HBITMAP)CopyImage(ii.hbmImage, IMAGE_BITMAP, 0, 0, 0);
```

两点注意：`ii.hbmImage` 是列表**内部**的位图，只读、**不能 DeleteObject**，要用就 `CopyImage`；
如果列表是 `ILC_COLOR32`，内部位图的 alpha 不会跟着 GDI 走，直接 BitBlt 会丢透明，
所以"复制出来自己画"只适合做诊断/灰化，不适合再塞回工具条。

图标来源优先级（`ui.c` 里 `tb_images()`）：

1. **宿主 image list 直取索引**（默认，首选，零成本）；
2. `ChmTransIcons.bmp`（宿主列表数量 < 42 时的替补，三格条，白底透明）；
3. `hhctrl.ocx` 资源 #108 切格子（`GetModuleHandleW(L"hhctrl.ocx")` 拿已加载模块，
   没有才 `LoadLibraryEx(... AS_DATAFILE|AS_IMAGE_RESOURCE)`，再 `StretchBlt` 缩放）；
4. GDI 自绘「译/原/设」。

日志会说明这次走的是哪条：
`[TB] 直接用宿主 image list: 16x16 共 42 张, 取 12/18/40 (hot 42 张, dis 42 张)`


## 图标（v5：直接用 hhctrl.ocx 内置位图）

`hhctrl.ocx` 的资源里有 **Bitmap #108（0x6C）**，一条横向 42 个图标的工具条位图，
背景是洋红色（色键）。原生那四个按钮画的就是它，所以最省事也最一致的做法是
直接从同一个位图里取格子，而不是自己画：

```c
hmod = LoadLibraryExW(L"C:\Windows\System32\hhctrl.ocx", NULL,
                      LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
strip = LoadImageW(hmod, MAKEINTRESOURCEW(108), IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION);
cell  = bm.bmWidth / 42;                 /* 16 或 24 */
key   = GetPixel(0, 0);                  /* 洋红, 不写死 */
StretchBlt(dst, ..., strip, idx * cell, 0, cell, bm.bmHeight, SRCCOPY);
ImageList_AddMasked(il, dst, key);
```

- `LOAD_LIBRARY_AS_DATAFILE | AS_IMAGE_RESOURCE` 把 ocx 当纯资源模块挂载，
  **不跑 DllMain、不加载代码、不管 32/64 位**，只读位图；
- 色键从整条位图的 (0,0) 读，不写死 `RGB(255,0,255)`；
- 目标图标尺寸跟着宿主 image list 走（`ImageList_GetIconSize`，100% = 16，150% = 24），
  `StretchBlt(HALFTONE)` 等比缩放居中；缩放会把边上像素混成"半洋红"，
  所以画在 32bpp DIB 上再做一遍"接近色键的像素拧回纯色键"，否则图标边上留一圈粉边；
- 三个按钮的图标序号在 `ChmTrans.ini` 里可改，不用重编译：

```ini
IconTrans=12     ; 第13个
IconToggle=18    ; 第19个
IconSet=40       ; 第41个
```

优先级：`ChmTransIcons.bmp`（可选，自己给） > hhctrl #108 > GDI 自绘「译/原/设」。
日志里会打 `[TB] #108 宽x高, 按 42 格算 => 每格 16x16; 透明色 RGB(255,0,255)`
和每个按钮最终的 `idx=`，尺寸/透明色不对一眼就能看出来。


## 图标（v4）

原生工具条上「隐藏 / 上一步 / 主页 / 选项(O)」那些图标**不是外挂图标库**的，
它们是 `hhctrl.ocx` 自带的位图，由 hhctrl 通过 `TB_SETIMAGELIST`（及
`TB_SETHOTIMAGELIST` / `TB_SETDISABLEDIMAGELIST`）挂到 `ToolbarWindow32` 上。
所以拿不到"某个 DLL 里的第 3 号图标"这种映射，只能拿到那个 `HIMAGELIST` 本身。

v4 的做法（不破坏宿主图标）：

1. `TB_GETIMAGELIST` 取回宿主那个 image list（只读借用，不替换）；
2. 用当前图标尺寸（`ImageList_GetIconSize`）做三张 16×16 / 24×24 的图：
   白色背景 + 黑色字「译 / 原 / 设」，`ImageList_AddMasked(il, bmp, RGB(255,255,255))`
   把白色当透明色追加进去，拿到新索引；
3. 同一张图再追加进 `TB_GETHOTIMAGELIST` / `TB_GETDISABLEDIMAGELIST`
   （没有就直接跳过），否则鼠标悬停时那个按钮会画成空白；
4. 按钮 `iBitmap = 新索引`，样式保持 `BTNS_SHOWTEXT`（非 LIST 模式），
   于是和原生按钮一样：图标在上、文字在下、`TBSTYLE_FLAT` 热跟踪；
5. 拖到另一个 DPI 的显示器时图标尺寸会变，watchdog 检测到
   `icx/icy` 不一致就 `TB_DELETEBUTTON` + 重加，重建一套新尺寸图标；
6. 想换好看点的图标：DLL 同目录放 `ChmTransIcons.bmp`，横向三格、每格 = 图标尺寸、
   白底透明。存在就用它，不存在就自绘字。

注意 `TB_SETIMAGELIST` 是**整条替换**：直接塞自己的 list 会把宿主的四个按钮图标搞没，
所以这里只追加、不设置。

# ChmTrans 注入版（路线 2）

在 Windows 的 CHM 阅读器窗口上贴一条翻译工具条：**翻译**（把当前页译成目标语言，译文插在原段落下面）、**原/译**（切换显示）、**设**（源/目标语言、在线接口、AI 接口）。

和路线 1（外部进程贴靠）的根本区别只有一句：**代码跑进宿主进程里，`IHTMLDocument2` 是真对象，不是无障碍代理。**

---

## 更新（v3：按钮直接长在原生工具条上）

| 变化 | 说明 |
|---|---|
| 不再自建浮动条窗口 | 三个按钮用 `TB_ADDBUTTONSW` 直接加进 CHM 自带的 `ToolbarWindow32`，排在它原有按钮后面（靠右） |
| 点击通知 | 给工具条的**通知父窗口**（一般是 `HH Parent`）挂一个瘦子类：只认我们那三个 id，其余 `CallWindowProc` 原样转发。**不用 `TB_SETPARENT`**——那个会把整条工具条的通知都改道，宿主自己的后退/前进/主页就失灵了 |
| 位置问题一次性消失 | 按钮属于原生工具条，随窗口移动/缩放/换主题一起走，不会再被盖住、也不会跑到窗口外 |
| 工具条宽度 | 加完按钮量一下最后一个按钮的右边界，超出控制区就**只向右加宽**，绝不动宿主原有按钮 |
| 宿主重建工具条 | 每 400ms 的 watchdog 用 `TB_COMMANDTOINDEX` 检查按钮是否还在，不在就补回来 |

## 更新（v2，针对真机第一轮反馈）

| 反馈 | 根因 | 改法 |
|---|---|---|
| 取不到页面文档对象 | ① `(LPARAM)0xFFFFFFFC` 在 x64 上被当成正的 4294967292，`WM_GETOBJECT` 收到的是个不存在的对象 id，mshtml 直接回 0；② 只试了第一个 `Internet Explorer_Server`，没试导航页/未就绪的那个 | OBJID 改用 `(LPARAM)(LONG_PTR)(LONG)(-4)`；候选窗口排队（IE_Server → DocObject View → Shell Embedding → HH Child，按可见面积排），逐个试 5 条路（含 `IWebBrowser2::Document`）；点翻译时最多重试 5 次共 1 秒 |
| 失败时只能看日志 | 没有现场信息 | 弹窗里直接给每条路 HRESULT（`OFL=…` / `AOFWdoc=…` / `WB2=…`）；日志追加 `[W]` 窗口树转储（pid/rect/可见性），相当于日志版 Spy++ |
| 工具条位置不在导航栏 | 默认是"贴正文页右上" | 默认改为**与原生工具条同一行、贴客户区右端**；右键可切回正文页右上 |
| 移动窗口后工具条消失 | 位置可能算出界，且父窗口不可见时会被 `ShowWindow(SW_HIDE)` 藏掉 | 一律夹进客户区（`0 ≤ x ≤ client.right-W`，`0 ≤ y ≤ client.bottom-H`），不再主动隐藏；每个 400ms 周期都 `HWND_TOP` 抬一次，翻译进行中也照样校位 |

---

## 一、为什么路线 1 死了，路线 2 就通了

路线 1 的日志已经把话说死（`ChmTrans.log`）：

| 尝试 | 结果 | 原因 |
|---|---|---|
| `AccessibleObjectFromWindow(…, IID_IHTMLDocument2, …)` | `0x80004002` E_NOINTERFACE | 跨进程拿到的是 `IAccessible` 代理 |
| `ObjectFromLresult(lr, IID_IHTMLDocument2, …)` | `0x80004002` | 服务端只 `LresultFromObject(IID_IAccessible, …)`，lresult 里压根没有文档接口 |
| AOFW 取 `IDispatch` 再 QI | `0x80004002` | QI 在本地代理上做，代理只认 `IAccessible/IDispatch` |
| `GetTypeInfo` 看类型名 | `IAccessible` | 同上，坐实了拿到的是无障碍对象 |
| `GetIDsOfNames("body")` | `0x80020006` | 代理不把名字转发给服务端 |

注入之后这三件事同时消失：

1. `QueryInterface` 作用在**真实的 mshtml 对象**上 → `IHTMLDocument2` 必成；
2. `GetIDsOfNames` 由服务端在**本进程内**解析 → `body` / `innerText` / `insertAdjacentHTML` 全部找得到；
3. 工具条可以建成 `HH Parent` 的**子窗口** → 不需要置顶、不需要 z 序斗法、不需要位数匹配、不需要贴靠。

---

## 二、文件清单

```
common.h        公共定义（Config / Seg / Attach / 消息 / 控件 ID）
dll.c           DLL 主体：起线程、扫 HH Parent、贴工具条、翻译调度、日志
dom.c           进程内取 IHTMLDocument2 + 段落收集 + 译文写回
ui.c            工具条窗口（子窗口）+ 设置窗口
translate.c     WinHTTP 翻译（在线接口 / AI 接口 / 切块 / 缓存）—— 与路线 1 完全相同
config.c        INI 读写 —— 只把路径从 exe 目录改成 DLL 目录
inject.c        注入器（OpenProcess + VirtualAllocEx + WriteProcessMemory + CreateRemoteThread）
build.bat       一次编出四个文件（调用 build64.bat / build32.bat）
build64.bat     x64：ChmTransDll64.dll + ChmTransInject.exe
build32.bat     x86：ChmTransDll32.dll + ChmTransInject32.exe
ChmTrans.ini    默认配置（放在 DLL 同目录）
README.md       本文件
```

产物四个：

```
ChmTransDll64.dll      x64 宿主（hh.exe、64 位 IDE）用
ChmTransDll32.dll      x86 宿主用
ChmTransInject.exe     x64 注入器
ChmTransInject32.exe   x86 注入器
```

四个文件和 `ChmTrans.ini` **放在同一个可写目录**（比如 `D:\Tools\ChmTrans\`）。不要放 `C:\Program Files`：INI 和日志都要写这个目录。

---

## 三、编译

1. Pelles C（装哪都行，脚本里 `PCDIR` 不对就改一行）。
2. 双击 `build.bat`（或命令行 `build.bat`）。

脚本会分别用 `pocc /Tx64-coff` 和 `/Tx86-coff` 编译，`polink /DLL` 出 DLL，`/SUBSYSTEM:WINDOWS` 出注入器。编译过程中 obj 会被改名成 `xxx_64.obj / xxx_32.obj`，两种位数互不覆盖。

---

## 四、使用

```
1) 先打开 CHM（hh.exe，或在 IDE 里按 F1 弹出的帮助窗口）
2) 运行 ChmTransInject.exe
3) 工具条自动出现在正文页右上角（可右键改位置）
```

命令行：

```
ChmTransInject.exe            找到就注入；没找到会等 60 秒（这期间打开 CHM）
ChmTransInject.exe -k         常驻监视，新开的阅读器自动注入
ChmTransInject.exe 1234       只处理 PID 1234
ChmTransInject.exe -u 1234    从该进程卸载
```

位数不用你操心：注入器发现目标是 32 位就自动去拉起同目录的 `ChmTransInject32.exe`（反之亦然）。

工具条右键菜单：贴正文页右上 / 贴工具条右侧 / 清除译文缓存 / 翻译设置… / 取消嵌入（隐藏工具条）。

---

## 五、注入与运行原理

**注入器**（`inject.c`）

```
EnumWindows 找 class == "HH Parent" 的窗口 -> GetWindowThreadProcessId
OpenProcess(PROCESS_CREATE_THREAD|VM_OPERATION|VM_WRITE|QUERY_INFORMATION)
VirtualAllocEx + WriteProcessMemory(DLL 全路径)
CreateRemoteThread(LoadLibraryW, 那个缓冲区)
WaitForSingleObject + GetExitCodeThread（返回 0 就是没加载上）
```

**DLL**（`dll.c`）

```
DllMain(PROCESS_ATTACH) -> DisableThreadLibraryCalls + CreateThread
新线程: CoInitializeEx(STA) -> cfg_init/cfg_load -> 注册窗口类
        SetTimer(NULL, 1, 400ms) + GetMessageW 循环
每拍:   已附加的逐个校活 -> 重排工具条位置 -> 抬到兄弟窗口最上层
        轻扫 FindWindowExW(NULL, ..., "HH Parent")；每 5 拍深扫一次子窗口
```

**取文档**（`dom.c`：候选窗口排队，逐个试，前一条通不通用下一条）

```
候选窗口: HH Parent 下所有 Internet Explorer_Server / Shell DocObject View / Shell Embedding / HH Child
          按 rank 升序、可见面积降序排队（最多 16 个）
每个候选依次试:
  1) SendMessageTimeoutW(w, WM_GETOBJECT, OBJID_CLIENT=-4, 2000ms) + ObjectFromLresult(IID_IHTMLDocument2)
     —— 带超时；OBJID 必须符号扩展成 0xFFFFFFFFFFFFFFFC，否则 mshtml 回 0
  2) ObjectFromLresult(IID_IDispatch) 再 QI
  3) ObjectFromLresult(IID_IAccessible) 再 QI
  4) AccessibleObjectFromWindow(w, OBJID_CLIENT, IID_IHTMLDocument2 / IID_IDispatch)
  5) AccessibleObjectFromWindow(..., IID_IWebBrowser2) 再 get_Document 再 QI
取 body: document.body，frameset 页面退 document.documentElement
```

**工具条**：不建窗口，直接往 `HH Parent` 下的 `ToolbarWindow32` 插按钮。

```
GetExtendedStyle |= TBSTYLE_EX_MIXEDBUTTONS      // 允许只有文字的按钮
TB_SETMAXTEXTROWS(1)
SetWindowLongPtrW(GetParent(tb), GWLP_WNDPROC, sub_proc)   // 瘦子类: 只拦我们三个 id
TB_ADDBUTTONSW(4, [分隔符, 翻译, 原/译, 设])      // I_IMAGENONE + BTNS_SHOWTEXT + BTNS_AUTOSIZE
量 TB_GETITEMRECT(最后一个按钮).right 与客户区宽, 超了就只向右加宽
```

卸载时 `TB_DELETEBUTTON` 逐个删掉，并把窗口过程还回去（`GetWindowLongPtrW == sub_proc` 才还，避免误伤）。宿主若重建工具条，watchdog 会重新挂、重新加按钮。

**翻译流程**：点「翻译」→ 主线程取文档、收集段落（`p/li/h1..h6/dt/dd` + 只含文本的 `td/th/div`）→ 起工作线程逐段 `tr_text`（STA + WinHTTP）→ 每段回 `WM_TR_PROG` 更新进度 → 全部结束回 `WM_TR_DONE` → 主线程 `insertAdjacentHTML("afterEnd", "<div …>译文</div>")`。

---

## 六、配置（`ChmTrans.ini`，与 DLL 同目录）

| 键 | 说明 |
|---|---|
| `Mode` | 0 = 在线翻译接口(GET)，1 = AI 接口(POST chat/completions) |
| `SrcLang` / `DstLang` | 源 / 目标语言，如 `en` / `zh-CN` |
| `OnlineUrl` | 支持 `{text} {from} {to}` 占位符 |
| `OutKey` | 在线接口返回 JSON 里的译文字段名（MyMemory 是 `translatedText`） |
| `AiUrl` / `AiKey` / `AiModel` | OpenAI 兼容接口 |
| `AiPrompt` | 支持 `{from} {to}` |
| `Headers` | 额外请求头，多条用 `\|` 分隔 |
| `DockMode` | 0 = 与原生工具条同一行、贴右端（默认），1 = 贴正文页右上 |

设置窗口里改完点「保存」即写回。注意 INI 是 ANSI：`AiPrompt` 想写中文，请用记事本另存为 UTF-16 LE（带 BOM），Windows 的 profile API 认这个。

---

## 七、排错

日志：DLL 同目录 `ChmTransDll.log`（UTF-8，超过 512KB 自动重来）。

| 现象 | 先看什么 |
|---|---|
| 注入器报 `OpenProcess 失败 5` | 目标进程权限高（管理员/受保护进程）→ 用管理员身份运行注入器 |
| `远程 LoadLibraryW 返回 0` | 位数不对，或 DLL 依赖缺失；确认同目录有对应位数的 DLL |
| 注入成功但工具条不出现 | 日志里有没有 `[A] attach … bar=…`；`bar=00000000` 说明建窗失败 |
| 点翻译弹「取不到页面文档对象」 | 弹窗正文就是诊断串：`[类名 句柄 pid=…] WM_GETOBJECT lr=0 / OFL=0x… / AOFWdoc=0x… / WB2=0x…`。`lr=0` 说明该窗口不认 OBJID；`0x80004005`(E_FAIL) 常见于文档还没建好；带「跨进程!」说明这个窗口不在宿主进程里，属于宿主把网页放到了别的进程 |
| 工具条上看不到按钮 | 看 `[TB] 加按钮 added=4 原按钮数=…`；`added=0` 说明该工具条不接受新按钮，`[TB] 工具条太窄, 向右加宽 …` 说明按钮被控制区裁掉、已自动加宽；宿主用 comctl32 v5（没有 mixed buttons）时文字按钮可能显示为空块 |
| 按钮点了没反应 | 日志 `[TB] 子类化通知父窗口 …` 后面没有动作，说明 WM_COMMAND 没经过我们挂的那个窗口——宿主换了工具条的父窗口；watchdog 会按 `GetParent(tb)` 重新挂 |
| 报「页面里没有 body」 | 该页是 frameset，已退到 `documentElement`；若仍失败看 `[D] body is NULL` |
| 工具条位置乱 | 右键切 `DockMode`；或宿主改了布局，等一拍自愈 |
| 宿主 Crash | 先 `-u PID` 卸载；再看日志最后一行在哪一步 |

**卸载**：`ChmTransInject.exe -u <PID>`，或直接关掉宿主窗口。想彻底不用就重启宿主进程。

---

## 八、和路线 1 的代码去向

| 路线 1 的东西 | 现在 |
|---|---|
| `is_hh_frame` / `target_bitness_ok` / `spawn_sibling` / `enum_top` / `tick` 里跨进程那套 | 删。改成进程内扫 `HH Parent` + 每拍校活 |
| `doc_fast` 打分选页、`enum_ie/enum_any` | 删。改成 `dom_find_ie`（自己进程里就一个正文页） |
| `try_hwnd` 的 WM_GETOBJECT/AOFW 双路 + ITypeInfo 探针 + `dom_probe` | 删。注入后 `GetTypeInfo` 只会说 `IHTMLDocument2` |
| 工具条 `WS_EX_TOPMOST + HWND_TOPMOST` 置顶贴靠、自绘浮动条 | 删。改成往原生 `ToolbarWindow32` 里 `TB_ADDBUTTONSW` |
| 托盘图标、`IDR_TRAYICON` 资源 | 删。注入的东西不该再占托盘；要藏就右键「取消嵌入」 |
| 崩溃过滤器 `SetUnhandledExceptionFilter` + polink `/map` 定位 | 删。进程是别人的，装全局过滤器等于给宿主挖坑；只留文件日志 |
| `dom.c` 的段落收集 / 写回 / 去重 / 蓝色左边框 div | 原样保留（只换文档来源） |
| `translate.c` | 原样保留 |
| `config.c` | 只改 `GetModuleFileNameW(g_hinst, …)`，INI 跟着 DLL 走 |
| `ui.c` 的设置窗口 | 保留；改成**非模态**（注入进程里不能开嵌套消息循环、不能 `EnableWindow` 宿主） |
| 主循环、托盘菜单、退出逻辑 | 删。改成 DLL 线程 + 400ms 定时器 |

---

## 九、已知边界

- **注入类工具会被安全软件盯**：公司终端管控环境下可能被拦或上报，这是工具性质决定的，不是代码问题。
- **不碰系统进程**：注入器只处理 `HH Parent` 窗口所属进程，不做全局注入、不挂钩子。
- **会动到宿主的工具条**：按钮是真正加进 hhctrl 的工具条控件里的，退出注入时会删干净并还原通知父窗口；若宿主自己在按钮数组上按索引做文章，理论上可能被影响（实测 hhctrl 不这么干）。
- **单一正文页假设**：一个 `HH Parent` 只取第一个 `Internet Explorer_Server`；CHM 的导航树是原生 `SysTreeView32`，不在翻译范围。
- **AI 通道是逐段请求**：长页面慢，建议先点一次「翻译」看进度 `n/total`，中途别关页面（段落数变了本次结果会丢弃并在日志里说明）。
