
# **FB-MES请求地址：**

**测试环境：<https://test-fb-mes.yiheda.com>**

**正式环境：<https://fb-mes.yiheda.com>**

## 文件上传

**接口地址**:`/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/fileUpload`

**请求方式**:`POST`

**请求数据类型**:`multipart/form-data`

**响应数据类型**:`*/*`

**接口描述**:<p>文件上传</p>

**请求参数**:

| 参数名称 | 参数说明 | 请求类型 | 是否必须 | 数据类型 | schema |
| -------- | -------- | -------- | -------- | -------- | ------ |
| multipartFiles | 上传文件集合，支持一次上传多个文件。表单字段名必须为 `multipartFiles` | query/form-data | 是 | array | MultipartFile |

**请求示例**:

```bash
curl -X POST "https://test-fb-mes.yiheda.com/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/fileUpload" \
  -H "Content-Type: multipart/form-data" \
  -F "multipartFiles=@/path/to/file1.pdf" \
  -F "multipartFiles=@/path/to/file2.png"
```

**响应状态**:

| 状态码 | 说明         | schema          |
| ------ | ------------ | --------------- |
| 200    | OK           | 文件上传结果DTO |
| 201    | Created      |                 |
| 401    | Unauthorized |                 |
| 403    | Forbidden    |                 |
| 404    | Not Found    |                 |

**响应参数**:

| 参数名称 | 参数说明 | 类型   | schema |
| -------- | -------- | ------ | ------ |
| fileKey  | 文件key  | string |        |
| fileName | 文件名   | string |        |

**响应示例**:

```javascript
{
  "rt_code": 0,
  "rt_msg": "success",
  "data": [
    {
      "fileKey": "73d9742d004a484d90325b6f102d9bc3",
      "fileName": "file1.pdf"
    },
    {
      "fileKey": "73d9742d004a484d90325b6f102d9bc4",
      "fileName": "file2.png"
    }
  ]
}
```

## 文件预览

**接口地址**:`/mes/basic/api/v1/apsFunction/fromAps/filePreview`

**请求方式**:`POST`

**请求数据类型**:`application/x-www-form-urlencoded,application/json`

**响应数据类型**:`*/*`

**接口描述**:<p>文件预览</p>

**请求示例**:

```javascript
POST https://test-fb-mes.yiheda.com/mes-fb-basic/mes/basic/api/v1/apsFunction/fromAps/filePreview
Content-type: application/json

["73d9742d004a484d90325b6f102d9bc2"]
```

**请求参数**:

**请求参数**:

| 参数名称 | 参数说明 | 请求类型 | 是否必须 | 数据类型 | schema |
| -------- | -------- | -------- | -------- | -------- | ------ |
| strings  | string   | body     | true     | array    |        |

**响应状态**:

| 状态码 | 说明         | schema      |
| ------ | ------------ | ----------- |
| 200    | OK           | 文件预览DTO |
| 201    | Created      |             |
| 401    | Unauthorized |             |
| 403    | Forbidden    |             |
| 404    | Not Found    |             |

**响应参数**:

| 参数名称 | 参数说明    | 类型   | schema |
| -------- | ----------- | ------ | ------ |
| fileKey  | 文件key     | string |        |
| fileName | 文件名      | string |        |
| url      | 文件预览url | string |        |

**响应示例**:

```javascript
{
  "rt_code": 0,
  "rt_msg": "success",
  "data": [
    {
      "fileKey": "73d9742d004a484d90325b6f102d9bc2",
      "fileName": "A01A34M-N-001-260514_step_text_safe.dxf",
      "url": "http://10.5.6.10:8080/yhd-service-FB-MES-temp/73d9742d004a484d90325b6f102d9bc2/A01A34M-N-001-260514_step_text_safe.dxf?X-Amz-Algorithm=AWS4-HMAC-SHA256&X-Amz-Date=20260608T024923Z&X-Amz-SignedHeaders=host&X-Amz-Expires=604800&X-Amz-Credential=KWD21MRDVFJ7SZN4C1W7%2F20260608%2Fus-east-1%2Fs3%2Faws4_request&X-Amz-Signature=e62f560b3200d8c5ed1396a69079b66b66e77817dc7da144f124ead1824a6ec6"
    }
  ]
}
```
