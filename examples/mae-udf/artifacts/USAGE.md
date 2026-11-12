# MAE Native UDF 使用说明

本文的相对文件路径以仓库中的 `examples/mae-udf/` 为基准。`native/src/UDF*.cpp` 按 Java UDF 类名分别保存业务实现，`native/include/udf` 保存接口和公共头文件，`native/src/RegisterMaeUdfs.cpp` 统一注册。

本目录将 MAE 的 17 个 UDF 编译为独立插件 `libmae_udf.so`，不加入 Omni 主构建。继续使用 MAE 原有 Java UDF jar 和 SQL 注册方式；插件通过 Java 完整类名匹配 Native 实现。

## 1. 编译

以下命令在 Linux 上执行。准备已支持动态 UDF 的、版本匹配的 Omni/Gluten 及 Omni 头文件和库。从拉取的 OmniOperator 仓库根目录进入本工程：

```bash
cd examples/mae-udf
cmake -S native -B native/build \
  -DCMAKE_BUILD_TYPE=Release \
  -DOMNI_HOME=/opt/omni-operator
cmake --build native/build -j
```

- `native`：CMake 工程目录，对应 `native/CMakeLists.txt`。`-S` 指定该文件所在的目录。
- `native/src`：实际的 C++ 源码目录。`native/CMakeLists.txt` 中的 `src/UDF*.cpp` 等路径相对于该 CMake 文件，因此指向这里。
- `native/include/udf`：接口及公共头文件目录。
- `native/build`：CMake 创建的构建目录，产物为 `native/build/libmae_udf.so`。
- `/opt/omni-operator`：已有 Omni 的安装目录，按实际环境替换；不是本 UDF 的源码目录。

本工程单独编译 UDF 插件，不需要重编整个 Omni。

如果安装目录只有带版本号的库名，在第一次命令中追加以下参数，替换为实际文件，三者必须与部署版本一致：

```bash
-DOMNI_VECTOR_LIBRARY=/实际路径/libboostkit-omniop-vector-版本.so \
-DOMNI_CODEGEN_LIBRARY=/实际路径/libboostkit-omniop-codegen-版本.so \
-DOMNI_OPERATOR_LIBRARY=/实际路径/libboostkit-omniop-operator-版本.so
```

头文件默认优先使用安装目录的 `lib/include`，其次使用本仓库 `core/src`。额外依赖头文件可通过 `-DOMNI_DEPENDENCY_INCLUDE_DIRS='/path/one;/path/two'` 指定。

## 2. 部署和启动

将编译得到的 `native/build/libmae_udf.so` 复制到 Driver 和各 Executor 节点的 `/opt/mae-udf/libmae_udf.so`（也可选择其他统一路径）。这是部署目录，与上述构建目录用途不同。确保各节点可以加载相同版本的 Omni 依赖库。

在已有可运行的 Spark+Gluten+Omni 启动命令中增加：

```bash
--conf spark.gluten.sql.columnar.backend.omni.udfLibraryPaths=file:///opt/mae-udf/libmae_udf.so \
--conf spark.gluten.sql.columnar.backend.omni.driver.udfLibraryPaths=file:///opt/mae-udf/libmae_udf.so
```

原有 MAE Java UDF jar、classpath 和 Omni 插件配置继续保留。尚未加载原 jar 时，使用 `--jars /实际路径/原MAE-UDF.jar` 分发；Driver/Executor 均须能加载对应 Java 类。配置应在 Spark 启动时传入。

首次使用本分支的 Scala UDF 接入功能，须重新编译并部署本次同步后的 `Gluten_zx` bundle（包含 JVM 和 `cpp-omni` Native 库），然后重启 Spark 应用。只替换 `libmae_udf.so` 不会更新 Gluten 的表达式转换逻辑。已有 Executor 路径修复保留，每个进程各自解析上述 `file://` 路径。

本分支也同步了配套动态 UDAF 引擎。首次升级这套 UDF/UDAF 框架时，应同时重新构建部署 `OmniOperator_zx` 与 `Gluten_zx`，使用同一套新头文件和运行库，再构建外部插件；不能让新版 Gluten 搭配缺少 UDAF 注册接口的旧 Omni 库。后续仅修改 MAE 标量插件业务逻辑时，仍可按第 1 节单独编译插件。

UDAF 的接口、示例和构建配置位于 Gluten 仓库的 `cpp-omni/src/udf/Udaf.h` 与 `cpp-omni/src/udf/examples/`；示例 `MyUDAF.cpp`、`MyExtraUDAF.cpp` 随框架迁移保留，构建开关为 `BUILD_CPP_UDAF_EXAMPLES`（默认关闭）。MAE 的这 17 个函数均为标量 UDF，`libmae_udf.so` 不因此新增业务聚合函数。

ARM 环境请使用包含 `string_ref.h` NEON 指针修复的 Omni SDK 头文件；编译 UDF 默认优先读取 `OMNI_HOME/lib/include`，仅更新仓库源码不会更新已安装头文件。

## 3. SQL 调用

以下为 Hive UDF 的注册方式，插件按 Java 完整类名匹配。新会话例如：

```sql
CREATE TEMPORARY FUNCTION calc_imeisv_type
AS 'com.huawei.mae.rdts.cbb.bench.hiveudf.UDFCalcImeisvType';

SELECT calc_imeisv_type(sv) FROM your_table;
```

SQL 函数别名可以自定；Java 类名、参数和返回类型必须与插件注册一致。以下是本插件注册的类（`UDF` 前缀属于类名）：

| Java 包 | Native UDF 类 |
| --- | --- |
| `com.huawei.mae.rdts.cbb.bench.hiveudf` | `UDFCalcImeisvType`、`UDFExtractTacFromIMEISV`、`UDFGenNrCellKey`、`UDFGetChangeAbnormalMrCnt`、`UDFGetChangeMrCnt`、`UDFGetModifyAbnormalMrCnt`、`UDFGetModifyMrCnt`、`UDFShardByLonLat` |
| `com.huawei.mae.rdts.sql.modelengine.hiveudf` | `UDFExistsSameFreqCellInEllipse`、`UDFExtractGNodeBSigUTCTime`、`UDFGenCGIStr`、`UDFGenCgi`、`UDFGenNeId`、`UDFSortNbMrList`、`UDFTranferDRsrp`、`UDFTranferDRsrq`、`UDFTranferDSinr` |

### Spark Java / Scala 注册入口

MAE 插件同时登记 Hive 类全名和 Scala 注册短名。Scala 短名按 Spark 注册时保存的拼写精确匹配，具体名称见 `native/src/RegisterMaeUdfs.cpp`。在 Driver 和 Executor 部署新版 `libmae_udf.so` 时，配套使用带严格 Scala UDF 签名校验的 Gluten。

匹配还要求参数个数、类型、顺序和返回类型一致。四个 MR 计数的 Scala 短名使用客户 Scala 的异常码和范围，Hive 类全名使用对应 Java 的规则。Scala 的 `getModifyMrCnt(int, struct)` 和 `getModifyAbnormalMrCnt(int, int, struct)` 接收按顺序排列的 `TargetgNodeBID`（INT 或 BIGINT）、`TargetCellID`（INT）、`TargetPCI`（INT）和 `TargetDLCarrierFreq`（INT），字段名区分大小写。Hive 类全名仍接收展开的标量参数。

未注册 Native 的 UDF 在符合类型、确定性和配置等条件的 SELECT 中可使用 Omni PartialProject，UDF 部分仍在 JVM 执行；不满足条件时保留 Spark fallback。这不表示 WHERE 中任意 UDF 都可下推。

`UDFGenNrCellKey` 包含 int/int、bigint/int、int/bigint、bigint/bigint 四个重载。插件精确匹配参数类型，不启用自动类型转换。`UDFExtractTacFromIMEISV` 要求 `0 <= start <= end <= 8`。

`existsSameFreqCellInEllipse` 接收两个 `struct<longitude:double,latitude:double>` 参数。和原 Java、Scala 实现一致，输入为 NULL 时也返回 `true`。使用这些 STRUCT 签名需要配套的 Gluten bundle。

Hive `UDFGenCgi` 支持 INT 和 BIGINT 类型的 `plmnId`。Hive `UDFSortNbMrList` 支持 RCA 使用的 `array<struct<plmnId:int,neId:bigint,cellId:int,rsrp:int,rsrq:int,carrierFreq:int>>`，按 RSRP 降序稳定排序，NULL 数组返回空数组。RCA 调用要求邻区元素及其 RSRP 非 NULL，违反时 Native 会报错。请配套使用支持 Hive GenericUDF 复杂类型签名校验的 Gluten。

`UDFTransBinary2Long` 继续使用原 Java 执行路径。

本插件尚需在目标 Linux Omni 环境完成编译、加载及 Spark 查询验证。检查 Native 加载和 FQCN 注册日志、执行计划，并对照原 Java 结果；查询成功本身不能证明 UDF 已执行 Native。
