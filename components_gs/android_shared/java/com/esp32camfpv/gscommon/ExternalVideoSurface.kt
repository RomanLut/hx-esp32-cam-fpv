package com.esp32camfpv.gscommon

import android.graphics.SurfaceTexture
import android.os.Handler
import android.os.HandlerThread
import android.view.Surface

/**
 * Decoder output for video the GS decodes with MediaCodec (OpenIPC live video, MP4
 * playback): a SurfaceTexture on the native renderer's GL_TEXTURE_EXTERNAL_OES texture.
 * Created, latched and released by native code on the renderer thread
 * (android_external_video.cpp); API 24/25 has no NDK ASurfaceTexture.
 */
class ExternalVideoSurface(textureId: Int, private val generation: Long) :
    SurfaceTexture.OnFrameAvailableListener {
    private val surfaceTexture = SurfaceTexture(textureId)
    private val outputSurface = Surface(surfaceTexture)

    init {
        // A dedicated looper: the main thread can be busy for many milliseconds (VR focus,
        // USB permission), and every wait there would delay the frame on screen.
        surfaceTexture.setOnFrameAvailableListener(this, frameHandler)
    }

    fun getSurface(): Surface = outputSurface

    override fun onFrameAvailable(texture: SurfaceTexture) {
        NativeCore.onExternalVideoFrameAvailable(generation)
    }

    /**
     * Renderer thread: latches the newest image; returns its timestamp (ns).
     * updateTexImage() takes the oldest queued image, one per call, so the images that
     * arrived since the last latch ([frames], at least 1) are all consumed; only the last
     * stays in the texture. Leaving them queued would add a frame of latency each time and,
     * once the queue is full, hold the decoder to the renderer's latch rate.
     */
    fun latch(matrix: FloatArray, frames: Int): Long {
        repeat(maxOf(frames, 1)) { surfaceTexture.updateTexImage() }
        surfaceTexture.getTransformMatrix(matrix)
        return surfaceTexture.timestamp
    }

    fun release() {
        surfaceTexture.setOnFrameAvailableListener(null)
        outputSurface.release()
        surfaceTexture.release()
    }

    private companion object {
        val frameThread = HandlerThread("gs-video-frames").apply { start() }
        val frameHandler = Handler(frameThread.looper)
    }
}
