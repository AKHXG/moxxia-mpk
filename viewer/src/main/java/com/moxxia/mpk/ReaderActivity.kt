package com.moxxia.mpk

import android.app.Activity
import android.app.AlertDialog
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.Color
import android.graphics.Matrix
import android.graphics.drawable.GradientDrawable
import android.net.Uri
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.view.Gravity
import android.view.MotionEvent
import android.view.ScaleGestureDetector
import android.view.ViewGroup
import android.widget.*
import java.io.File
import java.util.concurrent.Executors

/** MPK 专用阅读器：无需第三方库，直接用系统 JPEG 解码 */
class ReaderActivity : Activity() {

    private lateinit var img: ImageView
    private lateinit var seek: SeekBar
    private lateinit var pageLabel: TextView
    private lateinit var file: File
    private var count = 0
    private var index = 0
    private var scale = 1f
    private val matrix = Matrix()
    private val main = Handler(Looper.getMainLooper())
    private val io = Executors.newSingleThreadExecutor()
    private val cache = object : LinkedHashMap<Int, Bitmap>(4, 0.75f, true) {
        override fun removeEldestEntry(e: MutableMap.MutableEntry<Int, Bitmap>?): Boolean {
            if (size > 4) { e?.value?.recycle(); return true }
            return false
        }
    }
    private var loading = false

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        val uri = Uri.parse(intent.getStringExtra("uri") ?: "")
        val root = FrameLayout(this).apply { setBackgroundColor(Color.parseColor("#07080A")) }
        img = ImageView(this).apply { setBackgroundColor(Color.parseColor("#07080A")) }
        root.addView(img, ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT)

        val bottom = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(dp(14), dp(6), dp(14), dp(14))
            background = GradientDrawable().apply {
                colors = intArrayOf(Color.parseColor("#00000000"), Color.parseColor("#CC0B0D12"))
                orientation = GradientDrawable.Orientation.TOP_BOTTOM
            }
        }
        pageLabel = TextView(this).apply {
            setTextColor(Color.parseColor("#E8EDF6")); textSize = 13f; text = "…"
        }
        seek = SeekBar(this)
        seek.setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                override fun onProgressChanged(sb: SeekBar?, p: Int, fromUser: Boolean) {
                    if (fromUser) show(p)
                }
                override fun onStartTrackingTouch(sb: SeekBar?) {}
                override fun onStopTrackingTouch(sb: SeekBar?) {}
        })
        bottom.addView(pageLabel)
        bottom.addView(seek, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        root.addView(bottom, FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.BOTTOM))

        val top = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(dp(14), dp(18), dp(14), dp(8))
        }
        top.addView(TextView(this).apply {
            text = "← 返回"; setTextColor(Color.parseColor("#9FB4FF")); textSize = 14f
            setOnClickListener { finish() }
        }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        top.addView(TextView(this).apply {
            text = "校验"; setTextColor(Color.parseColor("#9FB4FF")); textSize = 14f
            setOnClickListener { doVerify() }
        }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        top.addView(TextView(this).apply {
            text = "信息"; setTextColor(Color.parseColor("#9FB4FF")); textSize = 14f
            setOnClickListener { showInfo() }
        }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        root.addView(top, FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.TOP))

        setContentView(root)
        setupGestures()
        io.execute { openFile(uri) }
    }

    private fun dp(v: Int) = (v * resources.displayMetrics.density).toInt()

    private fun openFile(uri: Uri) {
        try {
            val f = File(cacheDir, "read.mpk")
            contentResolver.openInputStream(uri)?.use { i -> f.outputStream().use { o -> i.copyTo(o) } }
                ?: throw IllegalStateException("无法打开文件")
            file = f
            val meta = Native.meta(f.absolutePath).split("|", limit = 5)
            if (meta[0] == "ERR") throw IllegalStateException("不是有效的 MPK 文件")
            count = meta[1].toInt()
            main.post {
                seek.max = (count - 1).coerceAtLeast(0)
                title = meta.getOrElse(4) { "" }.ifEmpty { "MPK" }
                show(0)
            }
        } catch (e: Exception) {
            main.post {
                AlertDialog.Builder(this).setMessage("打开失败：${e.message}")
                    .setPositiveButton("好") { _, _ -> finish() }.show()
            }
        }
    }

    private fun show(i: Int) {
        if (count <= 0) return
        index = i.coerceIn(0, count - 1)
        pageLabel.text = "${index + 1} / $count"
        seek.progress = index
        val hit = cache[index]
        if (hit != null) { img.setImageBitmap(hit); return }
        if (loading) return   // 有在途解码，结束后会按最新 index 重新调度
        val want = index
        loading = true
        io.execute {
            val bytes = Native.readPage(file.absolutePath, want)
            val bmp = bytes?.let { BitmapFactory.decodeByteArray(it, 0, it.size) }
            main.post {
                loading = false
                if (bmp != null) {
                    if (cache[want] == null) cache[want] = bmp else bmp.recycle()
                    if (index == want) { img.setImageBitmap(cache[want]); fit() }
                    else show(index)          // 用户已经翻到别的页
                }
            }
        }
    }

    private fun fit() {
        val d = img.drawable ?: return
        val vw = img.width.toFloat(); val vh = img.height.toFloat()
        if (vw <= 0 || vh <= 0) return
        val s = minOf(vw / d.intrinsicWidth, vh / d.intrinsicHeight)
        scale = s
        matrix.reset()
        matrix.postScale(s, s)
        matrix.postTranslate((vw - d.intrinsicWidth * s) / 2, (vh - d.intrinsicHeight * s) / 2)
        img.imageMatrix = matrix
    }

    private fun setupGestures() {
        var lastX = 0f
        var dragging = false
        val sd = ScaleGestureDetector(this, object : ScaleGestureDetector.SimpleOnScaleGestureListener() {
            override fun onScale(det: ScaleGestureDetector): Boolean {
                scale = (scale * det.scaleFactor).coerceIn(0.2f, 6f)
                matrix.postScale(det.scaleFactor, det.scaleFactor, det.focusX, det.focusY)
                img.imageMatrix = matrix
                return true
            }
        })
        img.setOnTouchListener { v, e ->
            sd.onTouchEvent(e)
            when (e.actionMasked) {
                MotionEvent.ACTION_DOWN -> { lastX = e.x; dragging = true }
                MotionEvent.ACTION_MOVE -> {
                    if (!sd.isInProgress && scale > 1.05f) {
                        matrix.postTranslate(e.x - lastX, 0f)
                        img.imageMatrix = matrix
                        lastX = e.x
                        dragging = false
                    } else if (!sd.isInProgress && scale <= 1.05f) {
                        if (kotlin.math.abs(e.x - lastX) > 8) dragging = false
                    }
                }
                MotionEvent.ACTION_POINTER_DOWN -> { dragging = false; true }
                MotionEvent.ACTION_UP -> {
                    if (dragging && scale <= 1.05f) {
                        if (e.x - lastX < -60) { show(index + 1); true }
                        else if (e.x - lastX > 60) { show(index - 1); true }
                    }
                    dragging = false
                }
            }
            true
        }
    }

    private fun doVerify() {
        Toast.makeText(this, "校验中…", Toast.LENGTH_SHORT).show()
        io.execute {
            val r = Native.verify(file.absolutePath, 4)
            val parts = r.split("|", limit = 2)
            main.post {
                AlertDialog.Builder(this)
                    .setTitle(if (parts[0] == "OK") "完整，未损坏" else "校验失败")
                    .setMessage(parts.getOrElse(1) { r })
                    .setPositiveButton("好", null).show()
            }
        }
    }

    private fun showInfo() {
        io.execute {
            val m = Native.meta(file.absolutePath).split("|", limit = 5)
            val txt = "版本 ${m.getOrElse(0) { "?" }}　页数 ${m.getOrElse(1) { "?" }}\n" +
                    "文件 ${fmtBytes(m.getOrElse(2) { "0" }.toLongOrNull() ?: 0)}\n" +
                    "原始 ${fmtBytes(m.getOrElse(3) { "0" }.toLongOrNull() ?: 0)}\n" +
                    "来源 ${m.getOrElse(4) { "" }}\n\n${Native.version()}"
            main.post { AlertDialog.Builder(this).setTitle("MPK 信息").setMessage(txt)
                .setPositiveButton("好", null).show() }
        }
    }

    private fun fmtBytes(b: Long): String = when {
        b >= 1L shl 30 -> "%.2f GB".format(b / 1073741824.0)
        b >= 1L shl 20 -> "%.1f MB".format(b / 1048576.0)
        b >= 1024 -> "%.0f KB".format(b / 1024.0)
        else -> "$b B"
    }

    override fun onDestroy() {
        super.onDestroy()
        io.shutdownNow()
        for (b in cache.values.toList()) b.recycle()
        cache.clear()
    }
}
