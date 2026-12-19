# 查看器参考实现（给你自己 App 用）

这个目录**不编进压缩 App**，是"怎么打开 .mpk"的完整实现，直接搬进你自己的工程即可。

## 文件

```
viewer/src/main/java/com/moxxia/mpk/ReaderActivity.kt   阅读器（翻页 / 缩放 / 拖动 / 校验 / 信息）
```

## 集成四步

**1. 拷文件**
把 `ReaderActivity.kt` 放进你的 `app/src/main/java/你的包名/` 下，改第一行 `package`。

**2. 拿内核**
阅读只需要三个 C 函数，`mpk_core.h` 里就有：

```c
int mpk_meta_get(const char *path, mpk_meta *m);
int mpk_index_entry(const char *path, uint32_t i, mpk_entry *e);
int mpk_read_page(const char *path, uint32_t i, void **out, uint64_t *len,
                  uint32_t *w, uint32_t *h, uint8_t *codec, uint8_t *cs,
                  uint16_t *dpi, uint32_t *page_id);
void mpk_free(void *p);
```

把 `core/*.c` 加进你的 `CMakeLists.txt`（只用 `mpk_core.c`、`mpk_hash.c`、`mpk_jpeg.c`、
`mpk_inflate.c` 也够读，`mpk_pdf.c` / `mpk_pack.c` 只有打包才需要），
`jni_bridge.c` 里的 `meta` / `pageInfo` / `readPage` / `verify` 四个函数直接复用。

**3. 声明 Activity**

```xml
<activity android:name=".ReaderActivity" android:exported="true"
    android:configChanges="orientation|screenSize|keyboardHidden" />
```

**4. 打开文件**

```kotlin
startActivity(Intent(this, ReaderActivity::class.java).putExtra("uri", uri.toString()))
```

## 关键点：解码交给系统

MPK 每页存的就是**标准 JPEG 流**（codec=0）或原始 RGB（codec=3），
所以阅读端不需要自带 JPEG 解码器：

```kotlin
val bytes = Native.readPage(path, index)                 // 取出这一页的 JPEG 字节
val bmp = BitmapFactory.decodeByteArray(bytes, 0, bytes.size)
```

灰度页（cs=0）解出来是单通道灰度 JPEG，系统同样能直接解。
RGB 页（codec=3）用 `Bitmap.createBitmap(w, h, ARGB_8888)` 逐像素填即可。

## 性能建议

- 页面 JPEG 只有 15~60KB，`BitmapFactory` 解码一页在 10~30ms，翻页无感；
- 做成 `LinkedHashMap` 三级缓存（示例里缓存 4 页），并用单线程串行 IO，
  快速拖动时只解最后一页（示例里用 `loading` 标志 + `index == want` 判断丢弃过期解码）；
- 3000 页的书不要一次性把索引读进内存 —— `mpk_index_entry` 是随机访问，够快。

## 校验

`Native.verify(path, 4)` 会跑头/尾/索引/逐页 CRC/全文件 SHA-256，
返回 `OK|报告` 或 `BAD|报告`。定位是"打开前先验一下"，防止打开损坏文件。
