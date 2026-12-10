package com.eko

import android.app.DownloadManager
import android.util.Log
import java.io.File
import java.net.HttpURLConnection
import java.net.URL
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.TimeZone

/** Enabled in support APKs built with -PlaylaDownloaderTrace=true. */
internal object DownloadTrace {
    private val file = File("/data/data/com.layla/cache/logs/rnbackgrounddownloader.log")
    private val timestamp = SimpleDateFormat("yyyy-MM-dd'T'HH:mm:ss.SSS'Z'", Locale.US).apply {
        timeZone = TimeZone.getTimeZone("UTC")
    }
    private val urls = Regex("""https?://[^\s<>"']+""", RegexOption.IGNORE_CASE)
    private val diagnosticHeaders = setOf(
        "accept-ranges", "age", "cache-control", "cf-cache-status", "cf-ray",
        "content-encoding", "content-length", "content-range", "content-type",
        "date", "last-modified", "retry-after", "server", "x-request-id"
    )

    private fun endpoint(value: String): String = try {
        val url = URL(value)
        val port = if (url.port == -1) "" else ":${url.port}"
        "${url.protocol}://${url.host}$port${url.path}"
    } catch (_: Exception) {
        "[invalid URL]"
    }

    fun record(id: String?, message: () -> String) {
        if (!BuildConfig.LAYLA_DOWNLOADER_TRACE) return
        try {
            val entry = urls.replace("task=$id ${message()}") { endpoint(it.value) }
                .replace('\r', ' ').replace('\n', ' ').take(8192)
            synchronized(file) {
                file.parentFile?.mkdirs()
                if (file.length() >= 2 * 1024 * 1024) {
                    file.renameTo(File(file.parentFile, file.name + ".1"))
                }
                file.appendText("${timestamp.format(Date())} $entry\n")
            }
        } catch (e: Exception) {
            Log.w("RNBackgroundDownloader", "Could not record download trace", e)
        }
    }

    fun response(id: String, connection: HttpURLConnection, code: Int) = record(id) {
        val headers = connection.headerFields.entries.mapNotNull { (name, values) ->
            when {
                name == null -> null // HTTP status line
                name.equals("Location", ignoreCase = true) ->
                    "Location=${values.map { location ->
                        try {
                            endpoint(URL(connection.url, location).toString())
                        } catch (_: Exception) {
                            "[invalid URL]"
                        }
                    }}"
                name.lowercase() in diagnosticHeaders -> "$name=${values.joinToString()}"
                else -> "$name=[redacted]"
            }
        }
        "${connection.requestMethod} ${connection.url} HTTP $code ${connection.responseMessage.orEmpty()} headers=$headers"
    }

    fun failure(id: String?, stage: String, error: Exception) = record(id) {
        "$stage exception=${error.stackTraceToString()}"
    }

    fun managerStatus(id: String, downloadId: Long, status: Int, reason: Int, reasonText: String,
                      bytes: Long, total: Long) = record(id) {
        val state = when (status) {
            DownloadManager.STATUS_PENDING -> "PENDING"
            DownloadManager.STATUS_RUNNING -> "RUNNING"
            DownloadManager.STATUS_PAUSED -> "PAUSED"
            DownloadManager.STATUS_SUCCESSFUL -> "SUCCESSFUL"
            DownloadManager.STATUS_FAILED -> "FAILED"
            else -> "UNKNOWN"
        }
        "DownloadManager id=$downloadId status=$status ($state) reason=$reason $reasonText bytes=$bytes/$total"
    }
}
