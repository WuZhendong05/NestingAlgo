# NestingAlgo

套料算法。

运行时全局配置文件为仓库根目录的 `config.json`。HTTP 响应 gzip 压缩由 `server.gzipEnabled` 控制，`true` 为开启，`false` 为关闭；字段缺省时按关闭处理。

当前最小配置示例：

```json
{
	"server": {
		"gzipEnabled": false
	}
}
```
