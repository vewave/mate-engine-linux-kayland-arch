using System;
using System.Collections;
using System.Linq;
using System.Runtime.InteropServices;
using Unity.Collections;
using UnityEngine;
using UnityEngine.Rendering;

public sealed class WaylandFrameBridge : MonoBehaviour
{
    const int DefaultCaptureRate=60, MaximumCaptureRate=60;
    RenderTexture texture; bool sourceHidden; ulong sequence;
    int captureRate=DefaultCaptureRate;
    Rect capturedRect;
    DesktopOutput capturedOutput;
    uint capturedFlags;
    // dma-buf export. The captured RT is handed to
    // libmatee_dmabuf.so, which exports it as a dma-buf on the render thread and
    // sends the fd + control meta to the presenter over the socket.
    IntPtr dmabufRenderEventFunc; bool dmabufExportEnabled;
    // Release-back pacing state. lastDmabufProduceTime is when we last
    // started a capture; dmabufReleaseBackTimeout bounds how long we wait for the
    // presenter's release-back before producing anyway, so a lost notice (or a
    // stalled presenter) never freezes the pet. Both are set in Start().
    double lastDmabufProduceTime, dmabufReleaseBackTimeout;
    // Socket mask production. The mask is computed from the live frame's
    // alpha on its own 15 Hz clock (MaskLoop), via its own AsyncGPUReadback
    // (maskPending), and sent over the dma-buf socket as a typed MASK message.
    // It runs independently of the control-header write. maskDownscale
    // (MATEENGINE_MASK_DOWNSCALE, default 4) downsamples the mask GPU-side (blit
    // into a smaller RGBA32 RT that is read back instead), shrinking the
    // GPU->CPU PCIe transfer by N^2; maskSeq is a dedicated counter that advances
    // per produced mask (independent of the frame sequence).
    int maskDownscale=4; bool maskPending; ulong maskSeq;
    RenderTexture maskTexture;
    byte[] maskBytes=Array.Empty<byte>(); int maskReqWidth, maskReqHeight; bool maskFlip;
    // Sender-side mask diagnostic (MATEENGINE_MASK_DIAG=1). Sampled to
    // once per 30 produced masks (~2 s at 15 Hz) so Player.log is not flooded;
    // logs the seq + timestamp of each sampled mask so mask production is
    // observable in Player.log.
    bool maskDiag; int maskDiagCount;
#if UNITY_STANDALONE_LINUX && !UNITY_EDITOR
    const string DmabufPlugin="matee_dmabuf";
    [DllImport(DmabufPlugin)] static extern void SetRenderTargetTexturePtr(IntPtr ptr);
    [DllImport(DmabufPlugin)] static extern void SetRenderTargetDimensions(int width, int height);
    [DllImport(DmabufPlugin)] static extern IntPtr GetRenderEventFunc();
    // Pass control data (placement/flags/output) to the
    // plugin so it can fill the dma-buf meta with real values. Called when
    // control data changes.
    [DllImport(DmabufPlugin)] static extern void SetControlData(
        float logicalX, float logicalY, float logicalW, float logicalH,
        uint flags, [MarshalAs(UnmanagedType.LPStr)] string outputName,
        float outputX, float outputY);
    // Release-back (producer backpressure). GetLastReleasedSeq is the
    // highest seq the presenter has consumed; GetExportCount is the seq of the
    // frame we last exported. While released < exported the previous frame is
    // still busy and we skip producing the next one (timeout fallback in Start).
    [DllImport(DmabufPlugin)] static extern ulong GetLastReleasedSeq();
    [DllImport(DmabufPlugin)] static extern ulong GetExportCount();
    // Deliver one alpha mask over the dma-buf socket as a typed MASK
    // message (no fd). alphaPtr points at width*height alpha8 bytes (pinned
    // managed memory, valid for the duration of the call); the plugin copies it
    // into its single-slot coalesce buffer. flip matches the frame's vertical
    // flip; seq identifies this mask (a dedicated counter, not the frame seq).
    [DllImport(DmabufPlugin)] static extern void SendMask(IntPtr alphaPtr, int width, int height, bool flip, ulong seq);
    // Input liveness. The plugin timestamps the last input message it
    // received over the dma-buf socket; this returns its age in milliseconds, or
    // -1 if no input has arrived yet. Update() uses it to decide whether the
    // presenter is live.
    [DllImport(DmabufPlugin)] static extern long GetLastInputAgeMs();
#endif

    [RuntimeInitializeOnLoadMethod(RuntimeInitializeLoadType.AfterSceneLoad)]
    static void Bootstrap()
    {
#if UNITY_STANDALONE_LINUX && !UNITY_EDITOR
        // Control data rides the
        // dma-buf meta. The presence of the dma-buf socket (set by launch.sh) is
        // the signal that a presenter is driving, so the bridge activates then.
        // The plugin reads MATEENGINE_DMABUF_SOCKET itself to connect.
        string socket=Environment.GetEnvironmentVariable("MATEENGINE_DMABUF_SOCKET");
        if (WindowManager.IsNativeWaylandSession && !string.IsNullOrWhiteSpace(socket)) {
            var host=new GameObject(nameof(WaylandFrameBridge)); DontDestroyOnLoad(host);
            host.AddComponent<WaylandFrameBridge>();
        }
#endif
    }

    IEnumerator Start() {
        string configuredRate=Environment.GetEnvironmentVariable("MATEENGINE_PRESENTER_FPS");
        if (!string.IsNullOrWhiteSpace(configuredRate)) {
            if (!int.TryParse(configuredRate,out captureRate) || captureRate<1 || captureRate>MaximumCaptureRate) {
                Debug.LogWarning($"Invalid MATEENGINE_PRESENTER_FPS '{configuredRate}'; using {DefaultCaptureRate}.");
                captureRate=DefaultCaptureRate;
            }
        }
        Debug.Log($"Wayland presenter capture: {captureRate} FPS, graphics API {SystemInfo.graphicsDeviceType}, vertical flip {!SystemInfo.graphicsUVStartsAtTop}.");
        // Resolution/scaling diagnostic (review issue #4). The capture RT is
        // created at Screen.width x Screen.height (see Capture()). Under
        // fractional scaling Unity may report LOGICAL pixels rather than the
        // display's physical pixels, in which case the RT is smaller than the
        // physical framebuffer and gets upscaled when the presenter draws it.
        // Log both Unity's view and the native resolution so the upscale (or
        // 1:1 mapping) is observable in Player.log.
        Debug.Log($"Wayland capture scaling: Screen={Screen.width}x{Screen.height}, native={Display.main.systemWidth}x{Display.main.systemHeight}, currentResolution={Screen.currentResolution.width}x{Screen.currentResolution.height}; RT will be created at the Screen size.");
        // Mask downsample factor. Default 4 = 1/16 the mask pixels;
        // measured no CPU effect and no visible UX change at N=4, so it is the
        // approved default (the GPU-side blit still shrinks the GPU->CPU PCIe
        // transfer by N^2). An explicit value >= 1 overrides; an invalid value
        // falls back to 1 (full resolution) so a
        // typo or "0" does not silently change behavior.
        string downscale=Environment.GetEnvironmentVariable("MATEENGINE_MASK_DOWNSCALE");
        if (!string.IsNullOrWhiteSpace(downscale)) {
            if (!int.TryParse(downscale,out maskDownscale) || maskDownscale<1) {
                Debug.LogWarning($"Invalid MATEENGINE_MASK_DOWNSCALE '{downscale}'; using 1.");
                maskDownscale=1;
            }
        }
        Debug.Log($"Wayland mask downscale: {maskDownscale}x per axis (GPU->CPU mask transfer 1/{maskDownscale*maskDownscale}).");
        // Sender-side mask diagnostic gate (sampled logging in
        // OnMaskReadback). Off by default; no overhead when unset.
        maskDiag=Environment.GetEnvironmentVariable("MATEENGINE_MASK_DIAG")=="1";
        InitDmabufExport();
        if (dmabufExportEnabled) StartCoroutine(nameof(MaskLoop));
        // WaitForSecondsRealtime rounds each wait up to the next Unity frame.
        // At a 144 Hz player rate, a 60 Hz wait therefore captures every third
        // frame (48 FPS). Check the deadline each rendered frame instead.
        double nextCapture=Time.realtimeSinceStartupAsDouble;
        double interval=1.0/captureRate;
        // The release-back timeout is a few frame intervals so a healthy
        // presenter (which releases every frame) never trips it, while a stalled or
        // dead presenter is bounded instead of freezing the pet. Set from the
        // capture interval so it scales with the configured rate.
        dmabufReleaseBackTimeout=interval*4.0;
        lastDmabufProduceTime=Time.realtimeSinceStartupAsDouble;
        while (enabled) {
            yield return new WaitForEndOfFrame();
            double now=Time.realtimeSinceStartupAsDouble;
            if (now<nextCapture) continue;
            // Skip this frame while the previous dma-buf is still busy
            // (not released) and we have not yet exceeded the timeout. Skipping the
            // capture avoids overwriting the RT the presenter is still reading.
            if (DmabufPreviousFrameBusy(now)) continue;
            Capture();
            lastDmabufProduceTime=now;
            nextCapture+=interval;
            if (nextCapture<now) nextCapture=now+interval;
        }
    }
    void Capture() {
        // Rendering into the RT
        // and issuing the dma-buf export are paced solely by the release-back gate
        // in the Start coroutine (which prevents overwriting the RT while the
        // presenter reads it).
        if (Screen.width<=0 || Screen.height<=0) return;
        var manager=WindowManager.Instance;
        if (manager==null || !manager.TryGetVisiblePetRect(out capturedRect)) return;
        var outputs=manager.NativeDesktop.Outputs;
        capturedOutput=outputs.OrderByDescending(o=>OverlapArea(o.Rect,capturedRect)).ThenBy(o=>(o.Rect.center-capturedRect.center).sqrMagnitude).FirstOrDefault();
        if (capturedOutput==null) return;
        capturedFlags=(WindowManager.PresenterTopmost || manager.NativeSitting)?1u:0u;
        if (!SystemInfo.graphicsUVStartsAtTop) capturedFlags|=2u;
        if (Matee.AvatarControls.AvatarControlPanel.KeyboardCaptureRequested) capturedFlags|=4u;
        if (manager.NativeSitting) capturedFlags|=8u;
        // Pass control data to the plugin so it can fill
        // the dma-buf meta with real values. Called every frame (cheap
        // mutex-guarded copy) so the plugin
        // always has the latest placement/flags/output. Guarded to the Linux
        // standalone player to match the SetControlData DllImport declaration.
        if (dmabufExportEnabled) {
#if UNITY_STANDALONE_LINUX && !UNITY_EDITOR
            SetControlData(capturedRect.x, capturedRect.y, capturedRect.width, capturedRect.height,
                          capturedFlags, capturedOutput.Name, capturedOutput.Rect.x, capturedOutput.Rect.y);
#endif
        }
        // Only recreate the RT when no GPU work is in flight on it. A Screen-size
        // change could otherwise Release+recreate the RT while the mask readback
        // (maskDownscale=1 reads back `texture` itself) is still pending. Deferring
        // the recreate by a frame is self-correcting and keeps the texture alive
        // until the callback has run.
        if (texture==null || (!maskPending && (texture.width!=Screen.width || texture.height!=Screen.height))) {
            if (texture!=null) texture.Release(); texture=new RenderTexture(Screen.width,Screen.height,0,RenderTextureFormat.ARGB32); }
        ScreenCapture.CaptureScreenshotIntoRenderTexture(texture);
        IssueDmabufExport();
        // Control data is passed to
        // the plugin via SetControlData above (it fills the dma-buf meta); the
        // display rides the dma-buf itself. `sequence` counts exported frames
        // and feeds the source-hide gate in Update(), which keeps the Unity source
        // window visible until the presenter is demonstrably showing frames.
        sequence++;
    }
    // The mask's own 15 Hz clock, independent of the capture rate and of
    // the control-header write. Each tick samples the live frame's alpha channel
    // via its OWN AsyncGPUReadback (maskPending coalesces production: at most one
    // mask readback in flight; a tick that finds one pending is skipped, never
    // queued). The deadline pattern matches the capture loop so the schedule is
    // frame-rate accurate. Only runs when the dma-buf export is enabled.
    IEnumerator MaskLoop() {
        const double interval=1.0/15.0;
        double nextMask=Time.realtimeSinceStartupAsDouble;
        while (enabled) {
            yield return new WaitForEndOfFrame();
            double now=Time.realtimeSinceStartupAsDouble;
            if (now<nextMask) continue;
            nextMask+=interval;
            if (nextMask<now) nextMask=now+interval;
            if (texture==null || maskPending) continue;
            // GPU-side downsample. When maskDownscale>1, blit the captured
            // frame into a smaller RGBA32 RT and read THAT back, so the GPU->CPU
            // PCIe transfer shrinks by N^2 (the point of the knob). The blit is
            // enqueued before the readback request on the same command stream, so
            // ordering is guaranteed; Unity's default (bilinear) sampling acts as
            // a small-area average, which suits a thresholded alpha mask.
            // maskDownscale==1 skips the blit entirely.
            int dstW=texture.width, dstH=texture.height;
            if (maskDownscale>1) {
                dstW=(dstW+maskDownscale-1)/maskDownscale; dstH=(dstH+maskDownscale-1)/maskDownscale;
                if (maskTexture==null || maskTexture.width!=dstW || maskTexture.height!=dstH) {
                    // Recreate only here (maskPending is false at this point, so no
                    // mask readback is in flight — same resize-race guard as the
                    // source RT in Capture()).
                    if (maskTexture!=null) maskTexture.Release();
                    maskTexture=new RenderTexture(dstW,dstH,0,RenderTextureFormat.ARGB32);
                }
                // Graphics.Blit mutates RenderTexture.active (it leaves it pointing
                // at dest). Save/restore it so downstream code that relies on the
                // active RT is not surprised — the same convention VRMLoader.cs and
                // MateScreenshotHandler.cs already use.
                var prevActive=RenderTexture.active;
                Graphics.Blit(texture,maskTexture);
                RenderTexture.active=prevActive;
            }
            // Capture the dimensions at request time: the readback copies the
            // texture as it is when the GPU processes the request, and the RT may
            // be recreated (resize) before the callback runs. Capture() defers
            // recreation while maskPending, so these stay consistent with the data.
            maskReqWidth=dstW; maskReqHeight=dstH;
            maskFlip=!SystemInfo.graphicsUVStartsAtTop;
            maskPending=true;
            // Request the source's NATIVE format (RGBA32), not an Alpha8 conversion.
            // AsyncGPUReadback's format-conversion path (asking for a format that
            // differs from the source, e.g. Alpha8 from ARGB32) is unreliable on
            // this Unity/version and can leave the callback unfired, which wedges
            // maskPending=true and starves mask production. Reading RGBA32 (the
            // same request the display readback uses) is proven to fire; we extract
            // the alpha channel in OnMaskReadback instead. When downsampling, the
            // blit target is also RGBA32 — the smaller RT shrinks the pixel count
            // (and thus PCIe bytes), not the bytes per pixel.
            AsyncGPUReadback.Request(maskDownscale>1?maskTexture:texture,0,TextureFormat.RGBA32,OnMaskReadback);
        }
    }
    // Mask readback completion. Hand the alpha bytes to the plugin over
    // the dma-buf socket. maskBytes is a reusable buffer (no per-mask alloc); it
    // is pinned for the SendMask call, which copies it into the plugin's
    // single-slot coalesce buffer. maskSeq advances per produced mask, so it
    // keeps moving even while the frame sequence stalls.
    void OnMaskReadback(AsyncGPUReadbackRequest request) {
        maskPending=false;
#if UNITY_STANDALONE_LINUX && !UNITY_EDITOR
        if (request.hasError) { Debug.LogWarning("Wayland presenter mask readback failed."); return; }
        if (maskReqWidth<=0 || maskReqHeight<=0) return;
        var data=request.GetData<byte>();
        // The readback is RGBA32 (4 bytes/pixel, the RT's native format); the mask
        // needs only the alpha channel, so extract it (every 4th byte, offset 3).
        int pixels=maskReqWidth*maskReqHeight;
        int expected=pixels*4;
        if (data.Length!=expected) { Debug.LogWarning($"Mask readback size {data.Length}; expected {expected}."); return; }
        if (maskBytes.Length!=pixels) maskBytes=new byte[pixels];
        for (int i=0;i<pixels;i++) maskBytes[i]=data[i*4+3];
        // The readback is already at the downsampled dimensions (the blit target
        // was read back), so no CPU-side resampling is needed — the PCIe bytes
        // shrank on the GPU.
        int w=maskReqWidth, h=maskReqHeight;
        var handle=GCHandle.Alloc(maskBytes,GCHandleType.Pinned);
        try {
            // Sampled sender-side diagnostic (see maskDiag field). Logs the
            // seq + timestamp of each sampled mask so mask production is
            // observable in Player.log.
            if (maskDiag && ++maskDiagCount>=30) { maskDiagCount=0; Debug.Log($"Wayland mask diag: sent mask seq {maskSeq} at {Time.realtimeSinceStartupAsDouble:F2}s"); }
            SendMask(handle.AddrOfPinnedObject(),w,h,maskFlip,maskSeq);
        }
        finally { handle.Free(); }
        maskSeq++;
#endif
    }
    // Resolve the export plugin once. dma-buf export is
    // unconditional. If
    // the plugin is somehow absent the export stays disabled and the presenter
    // stays blank (the image dies only on a truly catastrophic failure, by
    // design). Guarded to the Linux standalone player:
    // the plugin is Linux64-only and disabled in the Editor.
    void InitDmabufExport() {
#if UNITY_STANDALONE_LINUX && !UNITY_EDITOR
        try {
            dmabufRenderEventFunc=GetRenderEventFunc();
            dmabufExportEnabled=dmabufRenderEventFunc!=IntPtr.Zero;
        } catch (DllNotFoundException) {
            dmabufExportEnabled=false;
            Debug.LogWarning("libmatee_dmabuf.so is not available; dma-buf export disabled (presenter will stay blank).");
        }
#endif
    }
    // Hand the captured RT to the plugin on the render thread. IssuePluginEvent
    // must run after the frame's cameras have rendered so the texture holds a
    // valid, current GL handle; the plugin then wraps and exports it as a
    // dma-buf. The stored pointer is refreshed each frame so a resized RT is
    // never exported stale.
    void IssueDmabufExport() {
#if UNITY_STANDALONE_LINUX && !UNITY_EDITOR
        if (!dmabufExportEnabled || dmabufRenderEventFunc==IntPtr.Zero || texture==null) return;
        SetRenderTargetDimensions(texture.width,texture.height);
        SetRenderTargetTexturePtr(texture.GetNativeTexturePtr());
        GL.IssuePluginEvent(dmabufRenderEventFunc,0);
#endif
    }
    // True while the previous exported dma-buf has not been released by
    // the presenter and the timeout has not elapsed. Producer backpressure: when
    // true the capture coroutine skips this frame so it does not overwrite the RT
    // the presenter is still reading. Always false when the
    // plugin is absent.
    bool DmabufPreviousFrameBusy(double now) {
#if UNITY_STANDALONE_LINUX && !UNITY_EDITOR
        if (!dmabufExportEnabled) return false;
        if (now-lastDmabufProduceTime>=dmabufReleaseBackTimeout) return false;
        return GetLastReleasedSeq()<GetExportCount();
#else
        return false;
#endif
    }
    void Update() {
        bool presenterAlive=false;
#if UNITY_STANDALONE_LINUX && !UNITY_EDITOR
        // The presenter's liveness is the input heartbeat over the
        // dma-buf socket — the plugin timestamps the last input message it
        // received. If the plugin is absent the call throws and we treat the
        // presenter as not alive (the Unity source surface stays up).
        try { long inputAge=GetLastInputAgeMs(); presenterAlive=inputAge>=0 && inputAge<2000; }
        catch (Exception) { presenterAlive=false; }
#else
        presenterAlive=false;
#endif
        bool shouldHide=presenterAlive && sequence>=3 && WaylandInputInstaller.Ready;
        if (shouldHide!=sourceHidden && WindowManager.Instance!=null) {
            if (WindowManager.Instance.SetPresenterSourceHidden(shouldHide)) {
                sourceHidden=shouldHide;
                Debug.Log(shouldHide?"Wayland presenter is live; minimized the Unity source surface.":"Wayland presenter heartbeat stopped; restored the Unity source surface.");
            }
        }
    }
    static float OverlapArea(Rect a,Rect b) => Mathf.Max(0,Mathf.Min(a.xMax,b.xMax)-Mathf.Max(a.xMin,b.xMin))*Mathf.Max(0,Mathf.Min(a.yMax,b.yMax)-Mathf.Max(a.yMin,b.yMin));
    void OnDestroy() { if (sourceHidden && WindowManager.Instance!=null) WindowManager.Instance.SetPresenterSourceHidden(false); if (texture!=null) texture.Release(); if (maskTexture!=null) maskTexture.Release(); }
}
