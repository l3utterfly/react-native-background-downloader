package com.eko

import android.app.Application
import android.app.DownloadManager
import android.content.Context
import android.database.Cursor
import android.database.MatrixCursor
import android.net.Uri
import androidx.test.core.app.ApplicationProvider
import com.eko.utils.StorageManager
import com.facebook.react.bridge.Arguments
import com.facebook.react.bridge.BridgeReactContext
import com.facebook.react.bridge.JavaOnlyArray
import com.facebook.react.bridge.JavaOnlyMap
import com.facebook.react.bridge.PromiseImpl
import com.facebook.react.bridge.WritableArray
import com.facebook.react.bridge.WritableMap
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.Shadows.shadowOf
import org.robolectric.annotation.Config
import org.robolectric.annotation.Implementation
import org.robolectric.annotation.Implements
import org.robolectric.shadows.ShadowDownloadManager
import java.io.File

@RunWith(RobolectricTestRunner::class)
@Config(sdk = [33])
class PrivateDestinationTest {
  // DownloadManager's default Robolectric cursor lacks the provider columns
  // used by the library. Supply the paused row captured on Android 13.
  @Implements(DownloadManager::class)
  class StalledManager : ShadowDownloadManager() {
    companion object { var rowId = 0L }

    @Implementation
    override fun query(query: DownloadManager.Query): Cursor =
      MatrixCursor(arrayOf(DownloadManager.COLUMN_ID, DownloadManager.COLUMN_LOCAL_URI,
        DownloadManager.COLUMN_BYTES_DOWNLOADED_SO_FAR, DownloadManager.COLUMN_TOTAL_SIZE_BYTES,
        DownloadManager.COLUMN_STATUS, DownloadManager.COLUMN_REASON)).apply {
        if (requestCount > 0) addRow(arrayOf<Any?>(rowId, null, 0, -1,
          DownloadManager.STATUS_PAUSED, DownloadManager.PAUSED_WAITING_TO_RETRY))
      }
  }

  @Implements(Arguments::class, isInAndroidSdk = false)
  class BridgeArguments {
    companion object {
      @JvmStatic @Implementation fun createMap(): WritableMap = JavaOnlyMap()
      @JvmStatic @Implementation fun createArray(): WritableArray = JavaOnlyArray()
    }
  }

  @Test
  fun privateCacheDownloadStartsForegroundServiceOnAndroid13() {
    val app = ApplicationProvider.getApplicationContext<Application>()
    val module = RNBackgroundDownloaderModuleImpl(BridgeReactContext(app))
    val destination = File(app.cacheDir, "downloads/model.gguf")
    shadowOf(app).clearStartedServices()

    module.download(JavaOnlyMap.of(
      "id", "model", "url", "https://example.org/model.gguf", "destination", destination.path,
      "headers", JavaOnlyMap(), "progressInterval", 250, "progressMinBytes", 0.0,
      "isAllowedOverRoaming", true, "isAllowedOverMetered", true
    ))

    val manager = app.getSystemService(Context.DOWNLOAD_SERVICE) as DownloadManager
    assertEquals(0, shadowOf(manager).requestCount)
    assertEquals(ResumableDownloadService::class.java.name,
      shadowOf(app).nextStartedService.component?.className)
  }

  @Test
  @Config(shadows = [StalledManager::class, BridgeArguments::class])
  fun resumingStalledPrivateRowHandsItToServiceOnlyOnce() {
    val app = ApplicationProvider.getApplicationContext<Application>()
    val manager = app.getSystemService(Context.DOWNLOAD_SERVICE) as DownloadManager
    val destination = File(app.cacheDir, "downloads/model.gguf")
    val config = RNBGDTaskConfig("model", "https://example.org/model.gguf", destination.path)
    val rowId = manager.enqueue(DownloadManager.Request(Uri.parse(config.url)))
    StalledManager.rowId = rowId
    val storage = StorageManager(app, RNBackgroundDownloaderModuleImpl.NAME)
    storage.saveDownloadIdToConfigMap(mapOf(rowId to config))

    val module = RNBackgroundDownloaderModuleImpl(BridgeReactContext(app))
    module.getExistingDownloadTasks(PromiseImpl(null, null))
    shadowOf(app).clearStartedServices()
    module.resumeTask(config.id)

    assertEquals(0, shadowOf(manager).requestCount)
    assertEquals(emptyMap<Long, RNBGDTaskConfig>(), storage.loadDownloadIdToConfigMap())
    assertEquals(ResumableDownloadService::class.java.name,
      shadowOf(app).nextStartedService.component?.className)
    shadowOf(app).clearStartedServices()
    module.resumeTask(config.id)
    assertNull(shadowOf(app).nextStartedService)
  }
}
