# 修订记录<a name="change_history"></a>

|发布日期|修订记录|
|--|--|
|2026-12-30|第十四次正式发布。发布OmniOperator 2.3.0：新增迭代式哈希算法的实现优化OmniOperator Join算子；新增SVE sumInt64和SVE vertical hash table；新增支持from_unixtime和unix_timestamp表达式；新增数据湖格式支持：Paimon 1.4.1；新增远程Shuffle服务支持：Celeborn 0.5.2/0.5.3。|
|2026-06-30|第十三次正式发布。发布OmniOperator 2.2.0：新增ObjHashAggregateExec、InsertIntoHiveTable、GenerateExec、HiveTableScanExec支持；新增数据湖格式支持：Delta Lake 3.2.0、Hudi 0.15.0、Iceberg 1.5.0；新增LocalLimitExec、ExpandExec、BroadcastExchangeExec、ShuffleExchangeExec、DataWritingCommandExec、TakeOrderedAndProjectExec、BroadcastNestedLoopJoinExec、Union、Filter、SortExec、SortMergeJoinExec、WindowExec对Array/Map/Struct数据类型支持。|
|2026-03-30|第十二次正式发布。发布OmniOperator 2.1.0：新增InsertIntoHadoopFsRelationCommand支持插入HDFS、WriteFile支持ORC写入、Window支持Array数据分段、FileSourceScanExec支持Array数据读取、LocalLimitExec支持Array数据截取；新增支持datediff、pmod、charTypeWriteSideCheck、least、concat_ws、get_json_object表达式。|
|2025-12-30|第十一次正式发布。发布OmniOperator 2.0.0：新增适配Spark的适配层Gluten 1.3版本；SparkExtension新增支持concat_ws、regexp、regexp_replace、trim和floor表达式。|
|2025-06-30|第十次正式发布。Spark 3.3.1新增Parquet格式支持列式写入；新增支持操作系统CentOS 7.9。|
|2025-03-30|第九次正式发布。OmniOperator算子加速适配Hive引擎；新增支持Spark 3.4.3、Spark 3.5.2版本。|
|2024-12-30|第八次正式发布。OmniOperator算子加速适配Hive引擎；新增算子加速支持算子、表达式详情。|
|2024-09-30|第七次正式发布。新增支持greatest/contains表达式，支持含标量子查询表达式的filter算子不回退；优化TableScan、HashJoin、Shuffle、RollUp算子性能；优化OmniOperator算子加速部署形态，支持YARN模式下自动部署。|
|2024-06-30|第六次正式发布。OmniOperator算子加速内存优化，支持大宽表查询；新增支持not表达式、支持Spark insert场景下的AnsiCast表达式；新增对Hive引擎的支持，TPC-DS性能提升20%。|
|2024-03-30|第五次正式发布。新增支持Spark 3.3.1版本，TPC-DS性能提升30%；新增NullType数据类型，SubqueryBroadcast/Coalesce/Limit算子，instr/startswith/endswith函数，安全集群下ORC和Parquet格式数据处理，Window和HashAggregator算子的Spill功能，HashJoin、Sort和Aggregator算子的NEON指令优化。|
|2023-09-30|第四次正式发布。Spark 3.1.1版本TPC-DS性能提升30%；新增支持TopNSort、SortMergeJoin和Sort融合算子；新增支持Parquet数据格式处理。|
|2023-06-30|第三次正式发布。支持Spark 3.1.1版本成功运行TPC-DS数据集，性能提升20%。|
|2022-12-30|第二次正式发布。新增支持Spark 3.1.1版本，成功运行大数据联盟的10条SQL标准测试用例；新增支持UDF功能。|
|2022-06-30|第一次正式发布。OmniRuntime OmniOperator算子加速特性通过使用一个基础架构支撑不同引擎（例如Spark），减少重复优化工作，从而释放通用、异构算力，有效推动鲲鹏生态。|
