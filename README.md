
- [问题](#问题)
- [设计](#设计)
  - [组件和模块](#组件和模块)
  - [数据流](#数据流)
  - [接口和协议](#接口和协议)
  - [错误码和结构体等定义](#错误码和结构体等定义)
  - [库表设计](#库表设计)
  - [安全性](#安全性)
  - [代码组织](#代码组织)
  - [扩展性](#扩展性)
  - [测试](#测试)
- [编译](#编译)
  - [本地环境](#本地环境)
  - [三方依赖](#三方依赖)
- [操作](#操作)
- [遇到的问题](#遇到的问题)
- [扩展](#扩展)

## 问题

终端登录设计：
* 可注册登录；
* 同时只能在一台设备登录，多端登录时根据管理策略管理设备踢出情况；
* `C++`、`gRPC` 实现，`Bazel` 编译管理依赖，考虑数据、传输等安全。


## 设计

### 组件和模块

分三个模块：

1）客户端，发送操作请求(注册，登录，更新，登出)；

2）后台管理端，用于数据 `mock`，内部组件 `metrics` 观察，配置项动态变更（如设备踢出等），信息广播和查看用户数据等。后台管理端这些功能也可作测试用；

3）服务端，接收和处理用户和管理端的请求，其中登录后服务端保持与客户端的单向流（`stream`），通过阻塞队列，将变更的消息（更新、踢出、广播等）推送给客户端。

设计图如下：

![arch](https://www.plantuml.com/plantuml/svg/TP9HRiCW38RVEONLzrwWcdQHRK8Kd0ILG0PaqpJrxZEGfD1agAg8VzkOdyzW5o4wyBeV8YZjKKRjB6D2HkTX3kYNhL2ZflWav4tq22VZUcsvD1fjFC4lk--qN74iKTilz4a3Mfqp2ZsSIZC-2AiC-h3AQKdX5SnM-1_kyNF640FRnBK-JSj3z2Z6kZOjAfaHhiR9cxOzpvzRmfsLVzPCCypNkajoHjZU89GJ-2YcYTpPwoE6G7VbdVFVDFQISs-xPtF-l-f8WxOHRSD4HxH1wMod-pRMOypFrWIltWabHOZrB4f4SHM1NcNTrNEyJSwPZwFPvwXD-CSRkdlYPwzCtaN71pJJmn3wfL7XvNn-XHeebksfumM_Qb_4raQu54PWOwHkMYgU8DkL0B7-Rg4Gkhmr8LCcNUWgdLeEdlkcZEJWeR3Qn9eUMThJiulal2UMsy-Z3BOGb3M26vh0IW1BvEL8VcMsqFIupaOI77YGSTmEkC1DKxFHAVm3)


`server` 的主要模块说明如下：

* `Admin Handlers` 处理来自 `admin` 端的请求；
* `Client Handlers` 处理来自用户的请求，其中对服务端到客户端的流，采取了阻塞队列的方式。可考虑使用 `Redis` 的 [BRPOPLPUSH](https://redis.io/commands/brpoplpush) 命令或持久化效果更好的消息队列；
* `Hub` 管理用户的流和消息转发；
* `Utils` 为一些 `token` 生成/解码，`proto` 转换，`mock` 数据生成等方便函数或类；
* `DB` 存储用户注册登录等基本信息，配置了连接池。


操作可参考这里的录屏：

[![asciicast](https://asciinema.org/a/313861.svg)](https://asciinema.org/a/313861)

录屏中面板布局如下：
```
+------------------------------------------------------------------------------+
|                                                                              |
|                                                                              |
|                                  Admin Panel                                 |
|              (mock data, inspect, broadcast, config, getuser)                |
|                                                                              |
|                                                                              |
|------------------------------------------------------------------------------|
|                     |                     |                                  |
|     User1 Login1    |    User1 Login2     |                                  |
|                     |                     |                                  |
|---------------------+---------------------|          Server Panel            |
|                     |                     |                                  |
|     User2 Login1    |    User2 Login2     |                                  |
|                     |                     |                                  |
+------------------------------------------------------------------------------+
```


其中客户端与服务端交互有：

* 注册用户信息(`register`)；
* 登录(`login`)，并维持服务端到客户端的单向流，接收信息推送、保活等。推送信息可以是：变更的基本信息、系统广播信息，退出登录信息，在另一终端登录时原登录被踢出的通知信息等等，可根据消息类型灵活添加；用户在另一个终端登录时，会根据服务端配置的踢出策略（`kick_mode`, 1:踢出旧登录，2:保留旧登录，不能新登录）来执行是否登出原账号等操作；
* 修改基本用户信息(`update`)。此操作会返回成功，新的用户信息会通过服务端与客户端的单向流向客户端更新；
* 登出信息(`logout`)。此消息会在登录流中返回登出通知。

管理后台端与服务端的交互有（每条命令都带 `HMAC-MD5(secret, cmd|f1|f2|stamp)` 签名，搭在 `AdminReq.header.token` 上；`login-admin` 从第二个参数指定的部署配置读密钥，或用 `WX_AUTH_SECRET`，属受信侧，见 docs/issues.md 问题 7）：

* `Mock` 数据供客户端的各命令测试，由于做了签名校验，手动配置会麻烦，所以后端生成；
* 配置查看与设置（`config`），比如设置踢出模式、`token` 校验等级等；
* 服务端的 `metrics` 相关暴露（`inspect`），比如查询 `Hub` 中活跃流数、连接池的数据情况等；
* 获取用户基本信息（`getuser`）接口，查看操作中数据是否存在或是否更新；
* 广播（`broadcast`），其实也是为了测试流推送情况。

### 数据流

1. 用户与 `client` 端交互时，采用 `命令 JSON包体` 的格式，`client` 解析 `JSON` 包体并转为 `protobuf` 格式， `client` 与 `server` 交互采用 `grpc/protobuf`;
2. 用户与 `admin` 端交互时，采用 `命令 子命令1/数据1 子命令2/数据2 ` 的格式，其中后面两个参数根据具体的命令可选。`admin` 与 `server` 交互采用 `grpc/protobuf`。

由于 `Protobuf` 中定义的字段比较多，输入也不便，所以采用输入为 `JSON` 包体、`client` 将其转为 `protobuf` 格式再与 `server` 交互。另外由于做了一些签名校验，手动输入也会不大方便，所以`admin` 端提供了 `client` 端所有命令的即时 `mock` 数据,方便测试。

`client` 和 `admin` 收到 `server` 返回，以及 `server` 收到 `client` 和 `admin` 的请求，都做了转 `JSON` 输出，方便查看。 


### 接口和协议

对 `CommonHeaderReq` 一些说明：

1. 每个请求都会带这个字段。`user_name` 为 16位的 `alphanum`，`token` 是64位，`stamp` 是秒级时间戳。
2. 对注册请求，`token = md5(密码)+md5(验证码)`，实验中为方便测试，`mock` 数据生成的密码和验证码对应手机号中的中间四位和后四位。落库时另存每用户随机 `salt`，`passwd = md5(salt + token前32位)`（无盐 md5 的升级，见 docs/issues.md 问题 1）。
3. 对非注册请求，`token = HMAC-MD5(secret, src) + bin2hex(reverse(src))`，其中 `src` 为 `user_name|systemType|issuedAtMs`（带分隔符，便于服务端把签发时刻解析回来），`secret` 即服务端配置 `auth.token_secret`（可用环境变量 `WX_AUTH_SECRET` 覆盖，不落仓）。旧版是 `md5(src + user_name)` —— 密钥是公开用户名，人人可伪造 token；改为服务端密钥的 HMAC（rfc2104，手写于 `utils::hmacMd5`，不引依赖）后，token 只有服务端（`RegisterResp.token`）和持密钥的工具能签发。`src` 里带上 `user_name` 使 token 绑定归属人。有效期是**两个时钟**，缺一不可：`header.stamp`（调用方自填）须在 `auth.token_ttl_sec` 内 —— 防老请求重放；**token 自身的年龄**（`src` 里嵌的 `issuedAtMs` 与当前时刻之差）也须在 TTL 内 —— 否则 `Logout`/`UpdateBasicInfo` 这类不带请求级签名的路径上，偷到 token 只需每次把 `stamp` 填成当前时间就能永久使用（鉴权落地后的 review 发现，见 docs/issues.md 问题 1）。`auth.token_secret` 缺失、仍为源码占位符、或仍是曾写进仓库的演示密钥（`wx-v2-poc-shared-secret` 已在 git 历史里，与公开无异 —— 同样列入 denylist）时，服务端**拒绝启动**（fail-closed：拿着公开密钥上岗等于当签名机）。因此仓库自带的 `confs/server.json` **不含密钥**：部署必须自备私有密钥（自己的配置文件或 `WX_AUTH_SECRET`），冒烟测试则在运行时生成临时密钥写入临时配置（见 `tools/smoke_test.py`）。

对注册请求和登录请求，都会有一个签名校验，这个值为前面定义的所有字段的值转为字符串按序拼接成的长串的 `HMAC-MD5(secret, ·)` 值——没有密钥就无法重新签名，改动任何被签字段都会被抓到。`header` 里面的 `stamp` 一是可以做幂等处理，另外也参与 token 的有效期校验。

对 `CommonHeaderResp`，`code` 可参考 `defs.hpp` 中的枚举定义，`message` 为枚举值对应的字符串。鉴权失败为 `Auth_Failed`(8)，与请求格式错误（`Invalid_Header_Request`）分开。

登录按 `login_type` 分支（docs/issues.md 问题 1 的 80/20 修复）：`LT_Session` 校验 token（HMAC + 归属 + 双时钟有效期）；`LT_Password` 的 `token` 字段携带 `md5(密码)`（线路无明文；重放防护归 TLS），服务端比对 `md5(salt + 该值)`，恒定时间比较；其余类型（如未实现的 `LT_Phone`）明确拒绝，不再一律当作 token 登录。

**信任模型的边界（如实）**：`Register`/`Login` 的请求级 sign 目前用服务端密钥 HMAC，意味着发起注册/密码登录的一方必须持有 `auth.token_secret` —— 本 POC 里能走通这两条的是**受信侧工具**（`login-admin` 的 mock 命令，服务端代打），真实未登录客户端并不能直接发起。真正的客户端时序应为：

```
真实客户端（不持任何服务端密钥）
  1. 建 TLS 信道（防监听/防重放的前提，本 POC 未开）
  2. Register：上送 user_name + md5(密码) + 设备信息（无 sign，靠 TLS 保护）
  3. Login(LT_Password)：同上送 md5(密码)；服务端比对 salted hash，签发会话 token
  4. 后续请求（Logout/UpdateBasicInfo/LT_Session）：token 随身携带；
     sign 的密钥应从 **token/密码派生**（客户端本就该持有），而非服务端密钥
```

即：第 1、2 层的"密钥 = 服务端秘密"只该用在服务端自己/受信工具之间；对真实客户端，sign 密钥应该是**凭证本身**（token 或密码派生）。本 POC 把两层合并成了一把服务端密钥（mock 同路），代价就是上述"真实客户端不能自助注册/登录"；拆分 sign 密钥模型属下一轮工作（中型改动，见 docs/issues.md 问题 1 剩余）。另：`md5(密码)` 上线路属 pass-the-hash，持有者等同持有密码；管理面与普通会话共用同一把密钥 —— 均已在 issues.md 明标。

登录成功后的返回为 `stream` 类型的 `LoginResp`，对 `LoginResp`, `messages` 为 `repeated` 类型，可以有多种类型的消息推送，这里做了个抽象，`msg_type` 为可推送的消息类型（用户信息更新，接收广播信息，朋友圈更新，联系人更新，在另一台设备登录后被踢出等），`content` 字段比较灵活，可以是 `JSON` 包体。当然这也是为了实验操作方便。考虑传输效率等，用 `Oneof` 可能会更合适，但这会涉及到每次新增消息类型时逻辑中要添加 `proto` 逻辑适配，相比起来 `JSON` 要方便些。

登录按 `login_type` 分支校验，见上文；`mock` 工具与服务端读同一份配置（或同一个 `WX_AUTH_SECRET`），属于受信侧，可生成合法 token 与签名。

详细 `proto` 设计可见 [./apis/protocol/v1/login.proto](./apis/protocol/v1/login.proto)


### 错误码和结构体等定义

相关的有 消息类型，返回码，设备系统类型、设备类型、渠道类型，登录类型，用户状态还有相关的结构体等等，定义都在 [./apps/login/defs.hpp](./apps/login/defs.hpp) 中。

### 库表设计

共四张表：

* `user_basic_tab` 用户基本信息表，当前更新用户信息操作只会更新此表；
* `user_secure_tab` 用户安全信息表，原则上需要对 `passwd` 做 `bcrypt` 等加密，当前只做 `md5` 处理；
* `user_login_tab` 用户登录信息表，记录了 `login_time` 和 `system_type`，可还原 `token`。
* `user_register_tab` 用户注册信息表，只追加不修改;


用户新注册时，会同时写 `register`, `secure` 和 `basic` 三张表。原则上是一事务。但是依赖的三方库中~~似乎~~没找到事务支持。

用户登录时，会添加登录记录，登出或踢出时，会更新登出时间。

`register` 和 `login` 两张表中的 `ip` 字段操作中没有用到。

详细的数据表的 `schema` 可见 [./confs/login_db.sql](./confs/login_db.sql)


### 安全性

由于主要是实验性质，所以并没有依赖安全相关的重操作，但是在设计上，有这方面的考虑。

* 所有的请求都会对 `header` 做校验（包含 `timestamp` 和 `token`），来自 `client` 端的注册登录等 `upsert` 类请求会有签名校验；
* `gRPC` 的 `secure credentials`，启动选项里添加，实验中没有添加，添加证书操作可参考[示例](https://github.com/grpc/grpc/issues/9593)，注意证书的生成中的参数（`--days` 和 `CN`）。
* 用户数据表分安全信息和基本信息，安全信息中包含用户密码和手机号，原则上，密码需采用破解难度高的加密库（如`bcrypt`）,同时这个表最好置于另一个访问权限高的数据库中，通过专门的 `RPC` 服务调用。本次操作中，只取了 `md5` 码，同基本信息表置于同一数据库中直接访问数据库得到。
* 用户注册后，会返回 `token`，在随后的操作中，都会带着 `token` 来操作。但是不同的操作对 `token` 的安全等级不尽相同，因此对同一 `token` 也可能有不同的等级的鉴定。理想的方式是加密了些关键参数（如时间戳、系统类型），在需要调整安全等级时，虽然数据库没存储具体值，但是可以根据相关字段反解或合成，无需单独存储。（见上面对 `CommonHeaderReq` 的说明）。
* 用户输入校验，对注册和请求做签名校验（见上面说明）。对每个具体字段的长度，大小，格式等，这里没有做校验，后续可以参考 `Envoy` 的 [proto-gen-validate](https://github.com/envoyproxy/protoc-gen-validate)。
* 可考虑添加 `gRPC` 框架中的[健康检查](https://github.com/grpc/grpc/issues/13962)和拦截器，目前这两者处于 `experimental` 状态 ？
* 由于对配置项添加了脱敏处理（`to_json`），打印日志时不会打出具体的 `MySQL` 账号密码等配置；请求日志同样会抹掉所有 `token` 字段（副本上清除）——自 HMAC 鉴权上线后 `header.token` 就是可重放的凭证、密码登录分支里它载着 `md5(密码)`，日志只能留请求的形状，不能留钥匙（见 docs/issues.md 问题 1）。
* `SQL` 操作尽量模版化，用 `prepared statement`，目前所选的依赖包里，`prepared statement` 对查询操作结果 `fetch` 似乎有点问题( `exec` 操作没问题，所以写操作都可以用 `prepared statement`)，所以就直接用了 `query`。不过由于当前的查询参数都是`userName` 或 `phoneNumber`, 模式容易鉴定，所以问题不大。实验中的 `MySql` 依赖是基于官方接口的现代 `C++` 包装， 生产环境可改成支持 `ORM` 操作的依赖。
* 操作都是线程安全，资源管理上也都采用智能指针和 `RAII` 方式避免内存泄漏。

### 代码组织


代码组织如下。设计上将 `proto` 文件目录和服务逻辑分离，并没有按照 `bazel` 教程将 `proto` 文件和代码放在一起。

代码采用 `C++23` 编写（2020 年初版为 `C++17`），风格上参考 [`Envoy Proxy`](https://github.com/envoyproxy/envoy)，其中 `TODO` 或 三方依赖修改等用 `slonguo` 注释备注。

`proto` 做了版本的区分。

配置的时候，`proto` 文件的 `C++` 代码由 `Bazel` 的 `genrule`（`apis/BUILD`）在构建时调用 `protoc` + `grpc_cpp_plugin` 从 `apis/protocol/**` 现生成，**不**随仓库上库。此前是生成后连同代码一起上库的，但 `protobuf` 26 起 `C++` gencode 要求与运行时版本严格一致（`login.pb.h` 里有 `#if PROTOBUF_VERSION != ...` 硬校验），而本项目链接的是系统 `libprotobuf`：签入的生成文件在滚动发行版上就是定时炸弹，CI 的 `archlinux:latest` 只要系统 `protobuf` 比生成代码用的 `protoc` 新就编译失败。现生成则保证 gencode 与运行时永远出自同一次安装，也不再需要“生成代码与 `.proto` 不脱节”的校验（不存在陈的生成代码）。

`apps` 目录下，`utils` 和 `3rd` 为公用依赖，除了 `login`，其他的一些新增服务模块也可置于 `apps` 下。

执行文件的 `main` 入口文件直接置于 `apps` 下，如当前 `login_client.cc`, `login_admin.cc` 和 `login_server.cc`。由于目前接口不多，所以也将具体执行类和 `main` 置于同一文件中。随着接口和逻辑复杂性的提高，应单独提取出执行类到具体的业务目录下。

```text
.
├── Makefile                          # 对 bazel 构建和清理等命令的简单包装
├── README.md                         # 本文档
├── .bazelrc                          # 全局编译选项（clang、-std=c++23、mysql 头文件搜索路径）
├── MODULE.bazel                      # bazel 9 的 bzlmod 模块声明（bazel_dep rules_cc）
├── apis                              # proto 协议目录
│   ├── BUILD                         # genrule 调系统 protoc 现生成 gencode + cc_library，供 apps 依赖
│   └── protocol                      # 协议目录，按版本分（生成代码不上库，见上文“代码组织”）
│       └── v1                        # v1 为实验中用到的 proto
│           └── login.proto
├── apps                              # 服务代码主目录
│   ├── 3rd                           # 三方依赖，由于多是单文件，所以放在一起
│   │   ├── bin2ascii.hpp             #    十六进制和字符串间的转换
│   │   ├── json.hpp                  #    json 处理相关
│   │   ├── loguru.cc                 #    日志
│   │   ├── loguru.hpp
│   │   ├── magic_enum.hpp            #    枚举转字符串
│   │   ├── md5.cc                    #    md5
│   │   ├── md5.hpp             
│   │   └── sql                       #    mysql 封装接口，做了一些改动（见后文）
│   │       ├── mysqlplus.h
│   │       └── (sub dirs omitted)
│   ├── BUILD                         # 服务端 build 文件，依赖了 apis 的build
│   ├── login                         # 登录的一些功能性模块
│   │   ├── admin_handlers.cc         # admin handlers 处理 admin 的请求
│   │   ├── admin_handlers.hpp
│   │   ├── config.cc                 # 配置相关，对象可全 JSON 化
│   │   ├── config.hpp
│   │   ├── dao.cc                    # DB 连接 相关
│   │   ├── dao.hpp
│   │   ├── dao_iface.hpp             # IDao：服务层依赖的数据访问接口（便于注入测试替身）
│   │   ├── defs.hpp                  # 结构体，错误码，枚举 等定义
│   │   ├── hub.cc                    # stream 管理，消息转发
│   │   ├── hub.hpp
│   │   ├── proto_helper.cc           # 对象的 proto 和 JSON 协议转换助手
│   │   ├── proto_helper.hpp
│   │   ├── service.cc                # gRPC 服务实现（从 login_server.cc 抽出，便于测试）
│   │   ├── service.hpp
│   │   ├── session.hpp               # token 编解码
│   │   └── stream.hpp                # stream 对象
│   ├── login_admin.cc                # admin app的主逻辑
│   ├── login_client.cc               # client app的主逻辑
│   ├── login_server.cc               # server app的主逻辑
│   ├── tests                         # 测试相关(子目录里都是.cc文件，这里略去)
│   │   ├── xxx.cc(omitted)           # gtest 单元测试 + 登录流程集成测试(cc_test)
│   │   ├── fake_dao.hpp              #   IDao 的内存实现（测试替身，不连库）
│   │   └── login_service_env.hpp     #   进程内 gRPC 测试夹具（随机端口起 server）
│   ├── utils                         # 工具箱
│   │   ├── blocking_queue.hpp        #   阻塞队列，线程安全
│   │   ├── conn_options_jsonify.cc   #   对三方mysql依赖的连接选项的 json 对象化包装
│   │   ├── conn_options_jsonify.hpp
│   │   ├── conn_pool.hpp             #   连接池，线程安全
│   │   ├── pool_stats.hpp            #   连接池快照（inspect 命令用）
│   │   ├── strings.cc                #   常用字符串处理函数
│   │   ├── strings.hpp
│   │   └── time.hpp                  #   时间相关函数
├── confs                             # 配置
│   ├── BUILD                         #    导出 server.json 等供测试当 data 依赖
│   ├── docker-compose.yaml           #    服务的依赖组件，这里是 mysql
│   ├── login_db.sql                  #    库表结构
│   └── server.json                   #    server 配置
├── third_party                       # 系统库的 bazel 包装（grpc/protobuf、mariadb、gtest）
│   └── BUILD                         #    cc_library 形式提供 linkopts，供 apps/apis 依赖
└── tools
    └── smoke_test.py                 # 真 server + 真 mysql 的端到端冒烟脚本

```

### 扩展性

由于使用了 `gRPC`, 代码全部使用现代 `C++`，没有调用系统特有 `API`，原则上可以跨平台，只需修改 `Bazel` 的编译项即可（主要是 `MySQL` 依赖）。2026 年已实际完成 `macOS(Apple clang) -> Linux(Omarchy, clang 23)` 的移植验证。

字段枚举、接口、模式等方面都考虑到了可扩展性，基本不会影响框架改动。

**单实例假设（需如实点明）**：本服务当前不支持无状态水平扩展 ——
`Hub` 的会话/流表是**进程内存**（kick、推送跨不了进程），启动对账
`ReconcileOrphanedLogins` 也会把共享同一 `DB` 的**同侪实例的活会话行**误关
（`logout_time` 被盖上启动时刻）。同机多开或分片部署前，需要先把会话外置
（共享注册表 / 粘性路由），并给对账加实例归属（如 `instance_id` 列，只关
自己的行）。

### 测试

* 自动化测试（`bazel test //...`，或 `make test`）：10 个 `cc_test` 目标、177 个用例，
  用系统包 `gtest`（`//third_party:gtest{,_main}`），**不需要数据库**
  * 纯逻辑单测：`strings`（token 编解码/填充/裁剪/随机数，以及作为 SQL 入口护栏的
    `isAlphaNum`/`isNum` 对空串与高字节输入的判定）、`md5`、`bin2ascii`、
    `blocking_queue`（含 `pop_for` 超时与多线程不丢消息）、`defs`（错误码文案、
    消息类型判定、json 转换与脱敏）、`config`（配置文件解析、`kick_mode` 读写、
    序列化不外泄 db 口令、各 getter 按值返回，并顺带校验仓库里的 `confs/server.json`）、
    `proto_helper`/`session`（签名与 token 校验、注册字段与 schema 边界校验、
    `mock` 数据可被服务端接受且不会吐出越界枚举值）
  * `hub_test`：`Hub`/`StreamItem` 的注册、转发、超时取消息，以及 `DelUserIf`
    按流身份删除（问题 3 的护栏）
  * `conn_pool_test`：**连接池单测**。阻塞获取、获取超时、归还后唤醒等待者、
    坏连接被新连接替掉、借方消失后的回收、以及 `ConnGuard` 在异常路径下仍归还连接
    （问题 2 的护栏）。做法是把与 MySQL 无关的簿记部分抽成模板
    `utils::ResourcePool`（`apps/utils/conn_pool.hpp`）并用替身资源驱动，
    `ConnPool` 是它的 MySQL 实例化；此前这些路径只能靠代码评审
  * `login_service_test`：**登录流程集成测试**。`LoginServiceImpl` 通过随机端口
    起真实 gRPC server，用 `FakeDao`（`apps/tests/fake_dao.hpp`，实现 `IDao`）
    替代 MySQL，覆盖注册/重复注册/登录/改名/广播/踢下线（kick-old、kick-new）/
    登出/静默断连回收，以及 DB 抛异常时降级为 `INTERNAL`（问题 2 的回归）。
    为此把服务实现从 `login_server.cc` 抽成了 `apps/login/service.{hpp,cc}`，
    并给 `Dao`、`AdminHandlers` 加了依赖注入缝隙（`IDao`/`Hub`）
  * 尚未覆盖：`Dao` 的真实 SQL（需要数据库，见下面的冒烟脚本）、
    以及 `apps/tests` 下三个 `3rd` 库的 demo（`test-json`/`test-loguru`/`test-mysql`
    仍是 `cc_binary`，只保证能编过，不参与 `bazel test`）
* 消毒器（`.bazelrc` 里的 `--config`）：
  * `make test-san`：UBSan 跑全量测试。它已经抓到过 `SetKickMode` 被传入越界枚举值
    （`load of value 4242, which is not a valid value for type 'KickMode'`），
    以及早先 `bin2ascii` 用有符号 `char` 查表导致的越界读
  * `make test-asan`：ASan 只覆盖纯逻辑目标。预编译的系统 `libprotobuf` 未插桩，
    其表驱动 `TcParser` 在 ASan 下会段错误，因此链接 `protobuf`/`gRPC` 的测试暂不能用
    ASan 跑（需要以同样的插桩选项从源码构建 `protobuf`）
  * `make test-tsan`：TSan 跑真正有共享状态的测试（`Config` 的 `shared_mutex`、
    `Hub`、`BlockingQueue`、连接池）
* 告警：`.bazelrc` 默认打开 `-Wall -Wextra`，当前全仓库零告警；`make werror`
  （即 `--config=werror`）把告警升级为错误，CI 就是这么跑的
* CI：`.github/workflows/ci.yml` 在 `archlinux` 容器里执行
  `bazel build //... --config=werror`、`bazel test //...`、UBSan；protobuf/gRPC
  生成代码由 genrule 用容器内的 `protoc`/`grpc_cpp_plugin` 现生成（见 `apis/BUILD`），
  不存在“生成代码脱节”，也就不需要对应的校验步骤
* 端到端冒烟（需要 mysql）：`docker compose -f confs/docker-compose.yaml up -d`
  起库并导入 `confs/login_db.sql`，然后 `make smoke`（即 `python3 tools/smoke_test.py`），
  它用真实的 `login-server`/`login-client`/`login-admin` 走一遍全流程，
  并检查结束时 `hub` 已清空、连接池无租借残留
* 手工功能测试
  * `login-admin` 设计出来也是为了方便对外 `apis` 接口的测试，`login-client` 中可将 `login-admin` `mock` 出来的数据手动修改测试（注意同时修改 `sign` 值）
  * 一个 `login-client` 会话在 `login` 后会一直阻塞在读流上，`logout`/`update` 需要另开进程（这也是 README  walkthrough 用两个终端的原因）
* 性能测试：实验中没有要求，暂无添加。由于有了 `login-admin` 的数据 `mock`，原则上可以很好的批量生成数据进行并发性能测试。



## 编译

### 本地环境
```
Omarchy (Arch Linux)

clang: 23.1.3, 编译标准为 C++23（统一写在 .bazelrc 里，不再需要命令行传 --cxxopt）

Bazel: 9.3.1（已移除 WORKSPACE 和原生 cc_* 规则，改用 bzlmod：MODULE.bazel + rules_cc）

gRPC: 1.84.3, protobuf: 36.1（pacman 系统包，protoc 和 /usr/bin/grpc_cpp_plugin 由此提供）

MySQL 客户端库: mariadb-libs（MariaDB Connector/C，提供 /usr/include/mysql/mysql.h 和 libmariadb.so）

MySQL 服务端: docker compose 跑 mysql:8（当前 tag 解析为 8.4.x）
```

安装依赖：`sudo pacman -S --needed base-devel clang bazel grpc protobuf mariadb-libs gtest python`

对编译做了个简单的 `Makefile` 包装（完整列表见 `Makefile`）：

```makefile
build:        bazel build //apps:all
all:          build
test:         bazel test //...                        # 单测 + 集成测试，不需要数据库
test-san:     bazel test //... --config=san           # UBSan
test-asan:    ASan，只跑纯逻辑目标（见上文测试一节的原因说明）
test-tsan:    TSan，只跑有共享状态的测试
werror:       bazel build //... --config=werror       # 告警即错误（CI 用）
smoke:        python3 tools/smoke_test.py             # 真库端到端
all clean ...
```

`C++23` 标准和 `clang` 工具链的选择等编译选项统一放在 `.bazelrc` 中（`build --cxxopt=-std=c++23`、
`--repo_env=CC=clang`、`-Wall -Wextra`，以及 `san`/`asan`/`tsan`/`werror` 四个 `--config`），`Makefile` 保持干净。

注意到 `proto` 生成代码由 `apis/BUILD` 的 `genrule` 在构建时调用 `protoc` 和 `/usr/bin/grpc_cpp_plugin` 现生成，所以本地必须安装 `protoc` 和关联的 `grpc_cpp_plugin` 插件（`Arch` 系直接 `pacman -S protobuf grpc` 即可获得）。如果需要协议字段检查或 `HTTP` 转 `gRPC` 或根据协议生成 `Swagger` 文档注释，需要另安装类似 `protoc-gen-validate` 和 `grpc-gateway` 生态相关的插件（这两个目前对 `Golang` 和 `Python` 支持较好，对 `C++` 支持不是很完善）；届时把 `genrule` 里的 `protoc` 命令行扩上对应插件即可，`proto` 的编译环境也可以 `docker` 化。

直接 `make build` 即可，无需先生成 `proto`；但系统 `protobuf`/`grpc` 包升级后建议 `bazel clean` 再编（`genrule` 不把系统包版本当输入，不清理的话旧 gencode 会被继续复用，撞上前面说的运行时版本硬校验）。

### 三方依赖

设计上尽量减少依赖或尽量使用轻量级依赖。`gRPC`（1.84.3）和 `protobuf`（36.1）当前直接使用 `Arch` 系统包，通过 `third_party/BUILD` 的 `cc_library` 包装暴露给 `apps`/`apis`（见后文"遇到的问题"）；`MySQL` 客户端链接 `mariadb-libs`（MariaDB Connector/C，兼容官方 `mysql.h` C API）。除此之外还有以下 vendored 依赖（2026 年已刷新到上游最新版）：

* [JSON](https://github.com/nlohmann/json) (3.12.0)，对自定义结构体的序列化和反序列化处理非常方便（自定义 `to_json` 和 `from_json`）
* [MD5](https://github.com/joyeecheung/md5)，`MD5` 处理
* [loguru](https://github.com/emilk/loguru)（master, 2.2），日志库
* [magic_enum](https://github.com/Neargye/magic_enum) (0.9.8)，枚举转字符串
* [mysql modern cpp](https://github.com/daotrungkien/mysql-modern-cpp) `C++1x` 风格的 `MySQL` 包装。
  
由于这几个依赖都轻量，所以直接复制到本地的 `3rd` 目录下并做了相应调整。没有用到重一些的加解密库，没有依赖缓存等组件。

注意到 `mysql modern cpp` 只是基于官方的 `mysql.h` 做了一个现代 `C++` 的包装，并不是 `ORM`, 所以存在诸多问题。实际操作中应尽量选择 `ORM`。
在使用 `mysql modern cpp` 过程中，出现或调整了以下几个问题：

* 原工程文件是 `.sln`，可能只在 `Windows` 平台编译运行过，这里改为了 `Bazel` 的 `lib` 库（个人测试 `Mac` 平台可行），同时对相关文件做了重命名
* 没有事务支持（对应注册用户时写三张表的操作）—— 已补：`connection` 增加
  `set_autocommit()/commit()/rollback()` 包装（走 `mysql_autocommit`/`mysql_commit`/
  `mysql_rollback`），配合 `utils::TransactionGuard` 做 RAII 事务；注册路径已在真库上
  验证过中途失败回滚（两条已插入的记录不会残留）。因为连接是池化的，
  析构里必须把 `autocommit` 恢复成开，否则下一个借到这条连接的人会被关进事务
* 当年在 `Apple clang 11` 上编译此依赖需开启 `NO_STD_OPTIONAL` 宏（回退到 `std::experimental::optional` polyfill）；现已在 `clang 23 / C++23` 下移除该宏，直接使用 `std::optional`
* `C++20` 移除了 `std::iterator`，`result_iterator` 不再继承它，改为手写 `value_type`/`difference_type`/`iterator_category` 等成员；`conn_pool.hpp` 中 `what() const throw()` 改为 `noexcept`
* 添加了对 `connect_options` 的 `JSON` 序列化/反序列化处理（`conn_options_jsonify.hpp`）
* 头文件依赖调整
* `MySQL` 8.x 中移除了 `my_bool` 类型，这里做了修改
* 编译时 `std::move` 的调整
* `prepared_statement` 预处理时查询结果 `fetch` 似乎有问题，所以查询用了 `query` 接口，但是这里难防注入(目前通过参数校验来处理)。整体看，待换成 `ORM` 式的依赖

## 操作


首先需要配置对应的数据库和服务器，配置可见 `confs` 目录。对配置文件的说明如下：

配置里的对象全部可以 `JSON` 对象序列化和反序列化，关联的 `JSON` 字段见 `defs.hpp` 和 `connect_options_jsonify.hpp`，除了 `DB` 连接选项外，其他字段都是必选字段。

```json
{
    // server 配置
    "server": {
        "endpoint": "127.0.0.1:12345"
    },

    // admin 配置，这里可以动态更新，比如多终端登录时踢出模式配置，token 校验等级配置等
    "admin": {
        "kick_mode": 1
    },

    // db 配置，db 连接选项做了 json 序列化/反序列化
    "db": {
        "conn":{
            "server": "127.0.0.1",
            "port": 3306,
            "username": "root",
            "password": "passwd",
            "dbname": "login_db"
        },
        "pool_size": 10
    },

    // log 配置
    "log": {
        "file_name": "login.log",
        "file_mode": 0,
        "level": 0,
        "verbosity": 1
    }
}
```

操作可以参考前面的录屏示例。涵盖了所有的操作。 `login-client` 和 `login-admin` 默认地址取 `127.0.0.1:12345`，之后直接输入 `help` 查看所支持的操作，连接的时候需要注意看环境变量中是否有 `http_proxy`，如果有需要清理一下。

注意到：`register` 成功后，会返回一个 `token`。原则上，后续的操作都需要带这个 `token` 来校验。但实验中为了方便，没有取数据库里登录记录中的登录时间和系统类型，而是通过 `mock` 操作取当前时间和随机系统类型生成了 `token` 来校验。这就关联到了上面安全里说的 `token` 根据配置的安全校验等级来判断是否需要深度校验的问题。测试中跳过了这一环节，实操中可以在配置里的 `admin` 下添加一个 `token_check_level` 选项来控制。另外这里的 `token` 编码比较简单，后半部分可以直接看出来是做了转十六进制处理，实际中需要高级些的加解密方式。

`help` 命令：

对 `client`:

```
Usage: cmd json_data
cmds={login,register,update,logout}, use admin tool to generate JSON data.
```

对 `admin`：

```
--------------------------------------------------------------------------------
| command |   sub command/data  |                   descriptions               |
--------------------------------------------------------------------------------
|broadcast msg                   broadcast a message to test grpc stream.      |
--------------------------------------------------------------------------------
|config                                                                        |
|          set    json_config    eg:config set {"kick_mode":1}                 |
|          show                  show config info(db user/passwd obscured)     |
--------------------------------------------------------------------------------
|exit      (no args)             exit program. `exit` can also be `quit`, `bye`|
--------------------------------------------------------------------------------
|getuser   user_name             get user basic info.                          |
--------------------------------------------------------------------------------
|help                                                                          |
|          (no args)             `help` can also be `man`, `info`              |
|          specific_cmd          help info on specific command                 |
--------------------------------------------------------------------------------
|inspect   (no args)             show internal stats                           |
--------------------------------------------------------------------------------
|mock                                                                          |
|          login    user_name    eg: mock login minkovsky                      |
|          logout   user_name    eg: mock logout alexia                        |
|          register user_name    eg: mock register bob                         |
|          update   user_name    eg: mock update isaac                         |
--------------------------------------------------------------------------------
```


## 遇到的问题

2020 年初版（`macOS`）：

* 运行时，需关闭本地代理([issue](https://github.com/grpc/grpc/issues/9989))；
* 添加 `mysql` 的 `mysqlclient` 依赖在 `Mac` 下一直添加不上，可能是当前的 `MacOS` 下系统包含路径不对，通过这里的方法来[解决](https://stackoverflow.com/questions/58908156/why-bazel-not-search-system-include-paths)；
* `MacOS` 下用 `std::chrono` 相关的接口(`time_since_epoch`)获取当前时间戳，似乎有点[问题](https://stackoverflow.com/questions/45882606/why-does-clang-g-not-giving-correct-microseconds-output-for-chronohigh-res?noredirect=1&lq=1)（`time.hpp`）,不过这个不影响实验；
* `protobuf` 的 `MessageToJsonString` 函数在转换 `proto` 为 `JSON` 时，`uint64` 类型的值会被[转为字符串](https://github.com/protocolbuffers/protobuf/issues/2679)；
* `protoc` 本地生成的 `cpp` 文件和 `Bazel` 里生成的可能会因为版本不一致出现不兼容[问题](https://github.com/protocolbuffers/protobuf/issues/7137
)。

2026 年移植到 `Omarchy (Arch Linux)`：

* `Bazel` 9 已彻底移除 `WORKSPACE` 与原生 `cc_*` 规则：迁移到 `MODULE.bazel`（bzlmod），且所有 `BUILD` 需要显式 `load("@rules_cc//cc:defs.bzl", "cc_library", "cc_binary")`；
* `cc_library` 的 `copts` 不向依赖方传递、`includes` 又不接受绝对路径，而 `mysqlplus.h` 用尖括号引用 `mysql.h`：在 `.bazelrc` 全局加 `--cxxopt=-isystem` `--cxxopt=/usr/include/mysql` 解决（对应上面 `Mac` 下 `mysqlclient` 头文件路径问题的 `Linux` 方案）；
* `MariaDB Connector/C`（`mariadb-libs`）不支持 `MySQL` 8 默认的 `caching_sha2_password` 认证插件，服务端需退回 `mysql_native_password`。且当前本地 `mysql:8` 镜像已解析为 8.4.x，其中 `--default-authentication-plugin` 选项已被移除（替代项是 `--authentication-policy`），而 `mysql_native_password` 插件在 8.4 默认禁用（`--mysql-native-password` 默认 `OFF`）—— 直接设 `--authentication-policy=mysql_native_password` 会报 `Option --authentication-policy is set to an invalid value` 导致 `mysqld` 启动失败（崩溃循环还会把数据卷留成半初始化状态，需 `docker compose down -v` 重建）。`docker-compose.yaml` 最终写法：`command: --mysql-native-password=ON --authentication-policy=mysql_native_password`；
* `Arch` 上 `grpc_cpp_plugin` 位于 `/usr/bin/grpc_cpp_plugin`（`apis/BUILD` 的 `genrule` 引用的是这个路径）；
* `Arch` 的 `libgrpc++.so` 把 `absl` 静态链入自身，但生成代码（`.pb.cc`/`.grpc.pb.cc` 的内联模板）直接引用 `absl::*`/`utf8_range` 符号，链接期出现大量未定义引用：`third_party/BUILD` 的 `linkopts` 由 `pkg-config --libs protobuf grpc++ grpc` 生成完整闭包；
* 旧的 `apis/cpp` 生成文件会被 `protobuf` 36 的运行时版本校验拒绝，且引用 `gRPC` 1.27 的内部头 `grpcpp/impl/codegen/*`；现已改由 `apis/BUILD` 的 `genrule` 在构建时用当前工具链的 `protoc`/`grpc_cpp_plugin` 现生成，生成代码不再入库（见上文“代码组织”）；
* `protobuf` 36：`JsonPrintOptions::always_print_primitive_fields` 更名为 `always_print_fields_with_no_presence`；`JsonStringToMessage` 改为返回 `absl::Status`（用 `code()`/`message()`，不再是 `error_code()`/`error_message()`，注意与 `grpc::Status` 区分）；
* `gRPC` 1.84 时代 `<grpc++/grpc++.h>` 兼容头和 `grpc::string` 已不可用，改用 `<grpcpp/grpcpp.h>` 和 `std::string`；
* 老测试自身的小问题借机修复：`test-json` 对缺失字段 `get<int>()` 会抛 `type_error.302` 直接 abort（用旧版 3.7.3 头文件同样复现，属老 bug），已加 `try/catch`；`test-mysql` 中 `update person set avatar = floor(rand()*10)` 是故意的随机改数，非幂等属预期。

## 扩展

1. 阻塞队列替换为持久化等效果更好的常用的中间件；
2. 消息较多时，批量推送（`login.proto`的定义中消息已是`repeated`）；
3. （`gRPC`）请求日志打印采用拦截器模式（拦截器目前处于实验状态），健康检查，异步；
4. 请求字段校验用 `Envoy` 的 [Proto-gen-validate](https://github.com/envoyproxy/protoc-gen-validate)
5. `HTTP` 协议转 `gRPC` 和 `Swagger` 文档生成可参考 [grpc-gateway](https://github.com/grpc-ecosystem/grpc-gateway); 目前 `gateway` 官方不直接支持 [`C++`](https://github.com/grpc-ecosystem/grpc-gateway/issues/15)，不过有 `C++` 嵌入 `GO` 的[示例](https://github.com/yugui/grpc-gateway/tree/example/embed/examples/cmd/example-cxx-server)；
6. 编译环境和依赖 `docker` 打包。