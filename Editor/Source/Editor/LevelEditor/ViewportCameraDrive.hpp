#pragma once

// THE CONTROL CHANNEL'S CAMERA DRIVE (Camera.Spin / Camera.Glide / Camera.Tilt): a turn, a walk and a pitch the
// editor camera takes per step. A value with one operation; ControlService owns the one instance (written by
// `set Camera.*`, read by `properties Viewport`) and decides WHEN a step is taken - on a counted frame only, the
// rule the preview clock follows (ControlService::DrivenPreviewCounting), once per pose inside a frame burst
// (Common::FrameBurst::AdvancesOn). UE Movie Render Queue evaluates its camera per rendered frame the same way.

namespace Desert::Core
{
    class EditorCamera;
}

namespace Desert::Editor
{
    struct ViewportCameraDrive
    {
        float SpinDegreesPerFrame = 0.0f; ///< Camera.Spin: degrees the camera turns about world up per step
        float GlideCmPerFrame = 0.0f; ///< Camera.Glide: centimetres walked along the heading on the ground plane
        float TiltDegreesPerFrame = 0.0f; ///< Camera.Tilt: degrees pitched about the right axis (> 0 up), clamped
                                          ///< at +-kViewportCameraMaxPitch

        /// Any of the three is set: a step moves the camera.
        [[nodiscard]] bool Moves() const
        {
            return SpinDegreesPerFrame != 0.0f || GlideCmPerFrame != 0.0f || TiltDegreesPerFrame != 0.0f;
        }

        /// One step of the drive applied to @p camera, through the one placement (PlaceEditorCamera).
        void Step( ::Desert::Core::EditorCamera& camera ) const;
    };
} // namespace Desert::Editor
