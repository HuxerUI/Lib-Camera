// Hand-maintained module interface (`cpp_modules_gen = false`).
//
// Exports `huxerui::camera` and the active platform's GPU analysis adapter while
// guarding `<huxerui/web/camera_analysis.h>` (which includes `<emscripten/val.h>`)
// behind `#if defined(__EMSCRIPTEN__)`. Objective-C++ Metal adapters on macOS/iOS
// (`<huxerui/{macos,ios}/camera_analysis.h>`) require `__OBJC__` and remain header-included.

module;

#include <typeinfo>
#include <huxerui/camera.h>
#include <huxerui/camera_analysis.h>
#if defined(_WIN32)
#include <huxerui/windows/camera_analysis.h>
#elif defined(__ANDROID__)
#include <huxerui/android/camera_analysis.h>
#elif defined(__linux__)
#include <huxerui/linux/camera_analysis.h>
#elif defined(__EMSCRIPTEN__)
#include <huxerui/web/camera_analysis.h>
#endif

export module huxerui.camera;

export import huxerui;
export import huxerui.media;
export import huxerui.audiocapture;

export namespace huxerui::camera {
    using huxerui::camera::AdvancedAnalysisOptions;
    using huxerui::camera::AnalysisAccess;
    using huxerui::camera::AnalysisBackpressure;
    using huxerui::camera::AnalysisCaptureTime;
    using huxerui::camera::AnalysisConfig;
    using huxerui::camera::AnalysisCpuVisitor;
    using huxerui::camera::AnalysisDelivery;
    using huxerui::camera::AnalysisDispatch;
    using huxerui::camera::AnalysisError;
    using huxerui::camera::AnalysisErrorCode;
    using huxerui::camera::AnalysisFormat;
    using huxerui::camera::AnalysisFrameCallback;
    using huxerui::camera::AnalysisFrameId;
    using huxerui::camera::AnalysisFrameInfo;
    using huxerui::camera::AnalysisFrameLease;
    using huxerui::camera::AnalysisFrameView;
    using huxerui::camera::AnalysisGpuCompletion;
    using huxerui::camera::AnalysisGpuFrame;
    using huxerui::camera::AnalysisGpuInterop;
    using huxerui::camera::AnalysisImageInfo;
    using huxerui::camera::AnalysisInput;
    using huxerui::camera::AnalysisOptions;
    using huxerui::camera::AnalysisOutputFormat;
    using huxerui::camera::AnalysisOutputId;
    using huxerui::camera::AnalysisOutputRequest;
    using huxerui::camera::AnalysisOutputStatus;
    using huxerui::camera::AnalysisPixelFormat;
    using huxerui::camera::AnalysisPlaneView;
    using huxerui::camera::AnalysisPreviewMapping;
    using huxerui::camera::AnalysisProfile;
    using huxerui::camera::AnalysisRepresentation;
    using huxerui::camera::AnalysisRepresentationRequest;
    using huxerui::camera::AnalysisResult;
    using huxerui::camera::AnalysisRetention;
    using huxerui::camera::AnalysisState;
    using huxerui::camera::AnalysisStats;
    using huxerui::camera::AnalysisStatus;
    using huxerui::camera::AnalysisSubscription;
    using huxerui::camera::AnalysisSubscriptionOptions;
    using huxerui::camera::AnalysisSubscriptionState;
    using huxerui::camera::AnalysisSubscriptionStatus;
    using huxerui::camera::AnalysisTransfers;
    using huxerui::camera::CameraDevice;
    using huxerui::camera::CameraError;
    using huxerui::camera::CameraErrorCode;
    using huxerui::camera::CameraOptions;
    using huxerui::camera::CameraPreview;
    using huxerui::camera::CameraResult;
    using huxerui::camera::CameraSession;
    using huxerui::camera::CameraStatus;
    using huxerui::camera::CaptureFormat;
    using huxerui::camera::EnumerateDevicesAsync;
    using huxerui::camera::ExposureCompensation;
    using huxerui::camera::Facing;
    using huxerui::camera::FlashMode;
    using huxerui::camera::FrameProcessor;
    using huxerui::camera::FrameProcessorFactory;
    using huxerui::camera::FrameRateRange;
    using huxerui::camera::FrameTiming;
    using huxerui::camera::Install;
    using huxerui::camera::MirrorMode;
    using huxerui::camera::PhotoFlash;
    using huxerui::camera::PhotoOptions;
    using huxerui::camera::PreviewOptions;
    using huxerui::camera::PreviewOutput;
    using huxerui::camera::PreviewRotation;
    using huxerui::camera::SessionState;
    using huxerui::camera::Torch;
    using huxerui::camera::UseCamera;
    using huxerui::camera::Zoom;
}

#if defined(_WIN32)
export namespace huxerui::windows {
    using huxerui::windows::AnalysisD3D11Device;
    using huxerui::windows::AnalysisD3D11Encoder;
    using huxerui::windows::SubmitAnalysisD3D11;
}
#elif defined(__ANDROID__)
export namespace huxerui::android {
    using huxerui::android::AnalysisGlEncoder;
    using huxerui::android::AnalysisGlImage;
    using huxerui::android::SubmitAnalysisGl;
}
#elif defined(__linux__)
export namespace huxerui::linux {
    using huxerui::linux::AnalysisDmaBufEncoder;
    using huxerui::linux::AnalysisGlImage;
    using huxerui::linux::SubmitAnalysisDmaBufEgl;
}
#elif defined(__EMSCRIPTEN__)
export namespace huxerui::web {
    using huxerui::web::AnalysisWebGpuEncoder;
    using huxerui::web::SubmitAnalysisVideoFrame;
}
#endif
