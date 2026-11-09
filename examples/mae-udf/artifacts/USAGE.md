# MAE Native UDF 使用说明

本文的相对文件路径以仓库中的 `examples/mae-udf/` 为基准。`native/src/UDF*.cpp` 按 Java UDF 类名分别保存业务实现，`native/include/udf` 保存接口和公共头文件，`native/src/RegisterMaeUdfs.cpp` 统一注册。

本目录将 MAE 的 15 个 UDF 编译为独立插件 `libmae_udf.so`，不加入 Omni 主构建。继续使用 MAE 原有 Java UDF jar 和 SQL 注册方式；插件通过 Java 完整类名匹配 Native 实现。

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

## 3. SQL 调用

已注册的原 SQL 函数可继续调用。新会话需要注册时，例如：

```sql
CREATE TEMPORARY FUNCTION calc_imeisv_type
AS 'com.huawei.mae.rdts.cbb.bench.hiveudf.UDFCalcImeisvType';

SELECT calc_imeisv_type(sv) FROM your_table;
```

SQL 函数别名可以自定；Java 类名、参数和返回类型必须与插件注册一致。以下是本插件注册的类（`UDF` 前缀属于类名）：

| Java 包 | Native UDF 类 |
| --- | --- |
| `com.huawei.mae.rdts.cbb.bench.hiveudf` | `UDFCalcImeisvType`、`UDFExtractTacFromIMEISV`、`UDFGenNrCellKey`、`UDFGetChangeAbnormalMrCnt`、`UDFGetChangeMrCnt`、`UDFGetModifyAbnormalMrCnt`、`UDFGetModifyMrCnt`、`UDFShardByLonLat` |
| `com.huawei.mae.rdts.sql.modelengine.hiveudf` | `UDFExtractGNodeBSigUTCTime`、`UDFGenCGIStr`、`UDFGenCgi`、`UDFGenNeId`、`UDFTranferDRsrp`、`UDFTranferDRsrq`、`UDFTranferDSinr` |

`UDFGenNrCellKey` 包含 int/int、bigint/int、int/bigint、bigint/bigint 四个重载。插件精确匹配参数类型，不启用自动类型转换。`UDFExtractTacFromIMEISV` 要求 `0 <= start <= end <= 8`。

`UDFExistsSameFreqCellInEllipse`、`UDFSortNbMrList`、`UDFTransBinary2Long` 未注册 Native 实现，继续保留原 Java 执行路径。

本插件尚需在目标 Linux Omni 环境完成编译、加载及 Spark 查询验证。检查 Native 加载和 FQCN 注册日志、执行计划，并对照原 Java 结果；查询成功本身不能证明 UDF 已执行 Native。
