# Change History<a name="change_history"></a>

<table>
<thead>
  <tr>
    <th style="width: 30%">Date</th>
    <th style="width: 70%">Description</th>
  </tr>
</thead>
<tbody>
  <tr>
    <td>2026-12-30</td>
    <td>Released OmniOperator 2.3.0: <br><li>Added an iterative hash algorithm to optimize the OmniOperator Join operator.</li><li>Added SVE sumInt64 and SVE vertical hash table.</li><li>Added support for the from_unixtime and unix_timestamp expressions.</li><li>Added support for the data lake format Paimon 1.4.1.</li><li>Added support for the remote shuffle services Celeborn 0.5.2 and 0.5.3.</li></td>
  </tr>
  <tr>
    <td>2026-06-30</td>
    <td>Released OmniOperator 2.2.0: <br><li>Added support for ObjHashAggregateExec, InsertIntoHiveTable, GenerateExec, and HiveTableScanExec.</li><li>Added support for data lake formats: Delta Lake 3.2.0, Hudi 0.15.0, Iceberg 1.5.0.</li><li>Added support for LocalLimitExec, ExpandExec, BroadcastExchangeExec, ShuffleExchangeExec, DataWritingCommandExec, TakeOrderedAndProjectExec, BroadcastNestedLoopJoinExec, Union, Filter, SortExec, SortMergeJoinExec, and WindowExec for Array/Map/Struct data types.</li></td>
</tr>
  <tr>
    <td>2026-03-30</td>
    <td>Released OmniOperator 2.1.0: <br><li>Added InsertIntoHadoopFsRelationCommand to support insertion into HDFS, WriteFile to support ORC write, Window to support array data segmentation, FileSourceScanExec to support array data read, and LocalLimitExec to support array data truncation.</li><li>Added the expressions: datediff, pmod, charTypeWriteSideCheck, least, concat_ws, and get_json_object.</li></td>
  </tr>
  <tr>
    <td>2025-12-30</td>
    <td>Released OmniOperator 2.0.0: <br>Added the adaptation layer Gluten 1.3 for Spark, and added the concat_ws, regexp, regexp_replace, trim, and floor expressions for SparkExtension.</td>
  </tr>
  <tr>
    <td>2025-06-30</td>
    <td>Released OmniOperator 1.9.0: <br>Added the Parquet format and columnar write support for Spark 3.3.1, and added support for CentOS 7.9.</td>
  </tr>
  </tbody>
</table>
