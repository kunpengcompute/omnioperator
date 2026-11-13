# MAE Native UDF 使用说明

本文的相对文件路径以仓库中的 `examples/mae-udf/` 为基准。`native/src/UDF*.cpp` 按 Java UDF 类名分别保存业务实现，`native/include/udf` 保存接口和公共头文件，`native/src/RegisterMaeUdfs.cpp` 统一注册。

本目录将 MAE 的 17 个 UDF 编译为独立插件 `libmae_udf.so`，不加入 Omni 主构建。继续使用 MAE 原有 Java UDF jar 和 SQL 注册方式；插件通过 Java 完整类名匹配 Native 实现。

## 1. 编译

在 Linux 容器里，从 OmniOperator 仓库根目录执行。将 `OMNI_HOME` 设置为与运行环境配套的 Omni SDK 安装目录。

```bash
OMNI_HOME=/home/y00951726/PerformanceDemo/omni-operator-spark32 \
  bash examples/mae-udf/native/build.sh
```

脚本单独编译插件，在 `/tmp/mae-udf-build` 保存构建缓存，检查通过后将产物放到 `$OMNI_HOME/udf/libmae_udf.so`。默认使用 Release 和 `nproc` 并行编译。可追加 `--debug`、`--clean`（清理旧编译产物再重编）或 `-j 8`。也可从其他目录用脚本的绝对路径运行。

CMake 从 `$OMNI_HOME/lib` 找到 vector、codegen 和 operator 库，并核对文件名版本和 ELF 架构。SDK 头文件来自 `$OMNI_HOME/lib/include`。旧 ARM SDK 如果含有已知的 NEON 指针类型问题，CMake 仅在构建目录准备兼容头文件副本，安装目录保持原样。

## 2. 部署和启动

将编译得到的 `$OMNI_HOME/udf/libmae_udf.so` 分发到 Driver 和各 Executor 节点的同一绝对路径。确保各节点可以加载相同版本的 Omni 依赖库。

在已有可运行的 Spark+Gluten+Omni 启动命令中增加：

```bash
--conf "spark.gluten.sql.columnar.backend.omni.udfLibraryPaths=file://${OMNI_HOME}/udf/libmae_udf.so" \
--conf "spark.gluten.sql.columnar.backend.omni.driver.udfLibraryPaths=file://${OMNI_HOME}/udf/libmae_udf.so"
```

原有 MAE Java UDF jar、classpath 和 Omni 插件配置继续保留。尚未加载原 jar 时，使用 `--jars /实际路径/原MAE-UDF.jar` 分发；Driver/Executor 均须能加载对应 Java 类。配置应在 Spark 启动时传入。

首次使用本分支的 Scala UDF 接入功能，须重新编译并部署本次同步后的 `Gluten_zx` bundle（包含 JVM 和 `cpp-omni` Native 库），然后重启 Spark 应用。只替换 `libmae_udf.so` 不会更新 Gluten 的表达式转换逻辑。已有 Executor 路径修复保留，每个进程各自解析上述 `file://` 路径。

本分支也同步了配套动态 UDAF 引擎。首次升级这套 UDF/UDAF 框架时，应同时重新构建部署 `OmniOperator_zx` 与 `Gluten_zx`，使用同一套新头文件和运行库，再构建外部插件；不能让新版 Gluten 搭配缺少 UDAF 注册接口的旧 Omni 库。后续仅修改 MAE 标量插件业务逻辑时，仍可按第 1 节单独编译插件。

UDAF 的接口、示例和构建配置位于 Gluten 仓库的 `cpp-omni/src/udf/Udaf.h` 与 `cpp-omni/src/udf/examples/`；示例 `MyUDAF.cpp`、`MyExtraUDAF.cpp` 随框架迁移保留，构建开关为 `BUILD_CPP_UDAF_EXAMPLES`（默认关闭）。MAE 的这 17 个函数均为标量 UDF，`libmae_udf.so` 不因此新增业务聚合函数。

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

Hive `UDFGenCgi` 支持 INT 和 BIGINT 类型的 `plmnId`。RCA 通过 Hive `UDFSortNbMrList` 注册 `array<struct<plmnId:int,neId:bigint,cellId:int,rsrp:int,rsrq:int,carrierFreq:int>>`。排序遵循客户 Scala `UdfUtils.sortNbMrList`，按 RSRP 降序，同值保持输入顺序，NULL 数组返回空数组。RCA 调用要求邻区元素及其 RSRP 非 NULL，违反时 Native 会报错。请配套使用支持 Hive GenericUDF 复杂类型签名校验的 Gluten。

`UDFTransBinary2Long` 继续使用原 Java 执行路径。

本插件尚需在目标 Linux Omni 环境完成编译、加载及 Spark 查询验证。检查 Native 加载和 FQCN 注册日志、执行计划，并对照原 Java 结果；查询成功本身不能证明 UDF 已执行 Native。
