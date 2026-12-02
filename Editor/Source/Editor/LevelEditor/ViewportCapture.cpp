// VIEWPORT CAPTURE — see ViewportCapture.hpp. Moved out of EditorLayer.cpp unchanged (EDL-4).
#include <Engine/Core/Scene.hpp>
#include "Editor/LevelEditor/ViewportCapture.hpp"
#include "Editor/LevelEditor/SceneWorkspace.hpp"
#include <Common/Core/Core.hpp>
#include <Common/Core/JobSystem.hpp>
#include <Engine/Core/RenderTask.hpp>
#include <Engine/Graphic/SwapChain.hpp> // reading the PRESENTED frame back (shot.window)
#include <Engine/Graphic/SceneRenderer.hpp>
#include <Engine/Graphic/DisplayOutput.hpp>
#include <stb_image/stb_image_write.h>

#include <glm/gtc/packing.hpp>

#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include "Editor/Core/ProjectContext.hpp"
#include <Engine/Graphic/PixelPack.hpp>
#include <Common/Core/ResultStr.hpp>
#include <glm/glm.hpp>
#include <Engine/Graphic/RDG/RDGPassBindings.hpp>
#include <Engine/Graphic/Shader.hpp>
#include <optional>
#include <Common/Core/TemplateHelpers.hpp>
#include <Common/Core/Memory/Buffer.hpp>
#include <Engine/Graphic/RendererContext.hpp>
#include <Engine/Graphic/DefaultTextures.hpp>
#include <Engine/Graphic/FallbackTextures.hpp>
#include <cstdio>
#include <Engine/Graphic/Renderer.hpp>

namespace Desert::Editor
{
    namespace
    {
        // Every PNG this file writes: top row first, RGBA8, tightly packed. One spelling, so the flip and the
        // stride cannot differ between the thumbnail, the viewport shot and the window shot.
        bool WritePngRGBA8( const std::string& path, uint32_t width, uint32_t height, const uint8_t* rgba )
        {
            stbi_flip_vertically_on_write( 0 );
            return stbi_write_png( path.c_str(), static_cast<int>( width ), static_cast<int>( height ), 4, rgba,
                                   static_cast<int>( width ) * 4 ) != 0;
        }

        // The directory of a sequence is named on the command line and usually does not exist yet. Create it
        // rather than letting the writer fail on a path that is only missing a folder.
        bool CreateParentDirectory( const std::string& path )
        {
            const std::filesystem::path file = std::filesystem::path( path );
            if ( file.has_parent_path() && !file.parent_path().empty() )
            {
                std::error_code ec;
                std::filesystem::create_directories( file.parent_path(), ec );
                if ( ec && !std::filesystem::exists( file.parent_path() ) )
                {
                    LOG_ERROR( "[Shot] could not create '{}': {}", file.parent_path().string(), ec.message() );
                    return false;
                }
            }
            return true;
        }

        // A PFM (the Portable Float Map: "PF", the size, a negative scale for little endian, then float RGB rows
        // from the BOTTOM row up). @p rgb is top row first, tightly packed.
        bool WritePfmRGB32F( const std::string& path, uint32_t width, uint32_t height,
                             const std::vector<float>& rgb )
        {
            std::ofstream out( std::filesystem::path( path ), std::ios::binary );
            if ( !out )
                return false;
            out << std::format( "PF\n{} {}\n-1.0\n", width, height );
            const std::streamsize rowBytes = static_cast<std::streamsize>( width ) * 3 * sizeof( float );
            for ( uint32_t row = height; row-- > 0; )
                out.write( reinterpret_cast<const char*>( rgb.data() + static_cast<size_t>( row ) * width * 3 ),
                           rowBytes );
            return static_cast<bool>( out );
        }

        // A linear capture's raw RGBA16F texels (top row first, tightly packed) as float RGB in ABSOLUTE radiance:
        // each texel divided by the frame's @p preExposure (SceneRenderer::GetLinearCapturePreExposure), so two
        // frames compare in one unit whatever exposure each was rendered at.
        Common::ResultStr<std::vector<float>> AbsoluteRGBFromHalfRGBA( const std::vector<uint8_t>& texels,
                                                                       uint32_t w, uint32_t h, float preExposure )
        {
            const size_t     count       = static_cast<size_t>( w ) * h;
            constexpr size_t kTexelBytes = 4 * sizeof( uint16_t );
            if ( texels.size() != count * kTexelBytes )
                return Common::MakeFormattedError<std::vector<float>>(
                     "the linear capture is {} bytes, expected {}x{}x{} = {}", texels.size(), w, h, kTexelBytes,
                     count * kTexelBytes );
            if ( !( preExposure > 0.0f ) )
                return Common::MakeFormattedError<std::vector<float>>(
                     "the linear capture's pre-exposure is {}; radiance cannot be recovered from it",
                     preExposure );
            const float        toRadiance = 1.0f / preExposure;
            std::vector<float> rgb( count * 3 );
            for ( size_t texel = 0; texel < count; ++texel )
            {
                uint16_t halves[3] = {};
                std::memcpy( halves, texels.data() + texel * kTexelBytes, sizeof( halves ) );
                for ( size_t c = 0; c < 3; ++c )
                    rgb[texel * 3 + c] = glm::unpackHalf1x16( halves[c] ) * toRadiance;
            }
            return Common::MakeSuccess( std::move( rgb ) );
        }
    } // namespace

    // The LIVE readback, after a device-idle wait: only for a picture that belongs to no frame (the project
    // thumbnail). A shot names its frame and writes that frame's own copy (WriteFrameCopyPng).
    Common::BoolResultStr ViewportCapture::ReadViewportRGBA8( std::vector<uint8_t>& outPixels, uint32_t& outWidth,
                                                              uint32_t& outHeight )
    {
        if ( !m_Workspace.ActiveScene() )
            return Common::MakeError<bool>( "no scene to capture" );

        Graphic::Renderer::GetInstance().WaitDeviceIdle();

        auto img = m_Workspace.ActiveScene()->GetFinalImage();
        if ( !img )
            return Common::MakeError<bool>( "scene has no final image" );

        // Г13: ReadPixelsRGBA8 answers instead of returning an empty vector for every kind of failure.
        // The size check below is kept and now means only what it says — this arm carries the reason.
        auto read = img->ReadPixelsRGBA8();
        if ( !read.IsSuccess() )
            return Common::MakeFormattedError<bool>( "readback refused: {}", read.GetError() );

        outPixels = read.ExtractValue();
        outWidth  = img->GetWidth();
        outHeight = img->GetHeight();
        if ( outPixels.size() != static_cast<size_t>( outWidth ) * outHeight * 4 )
            return Common::MakeFormattedError<bool>( "readback is {} bytes, expected {}x{}x4 = {}",
                                                     outPixels.size(), outWidth, outHeight,
                                                     static_cast<size_t>( outWidth ) * outHeight * 4 );
        return BOOLSUCCESS;
    }

    Common::BoolResultStr ViewportCapture::WriteProjectThumbnail()
    {
        // The picture belongs to a project, so with no project there is nowhere for it to go. Not an
        // error: the editor can be running a scene that was opened without one.
        const std::string projectDirectory = Desert::Project::ProjectContext::Directory();
        if ( projectDirectory.empty() )
            return BOOLSUCCESS;

        std::vector<uint8_t> px;
        uint32_t             w = 0;
        uint32_t             h = 0;
        if ( const auto read = ReadViewportRGBA8( px, w, h ); !read.IsSuccess() )
            return read;
        if ( w == 0 || h == 0 )
            return Common::MakeError<bool>( "the viewport has no size" );

        // 16:9 window out of the middle of whatever the viewport is, then a box downsample to the
        // fixed output size. Cropping rather than squashing, because a squashed frame is a picture
        // of the wrong world; centre rather than top, because the interesting part of a viewport is
        // where the camera is pointed.
        constexpr uint32_t kOutW = 512;
        constexpr uint32_t kOutH = 288; // 16:9 — the aspect the launcher's grid is built out of

        uint32_t cropW = w;
        uint32_t cropH = ( w * kOutH ) / kOutW;
        if ( cropH > h )
        {
            cropH = h;
            cropW = ( h * kOutW ) / kOutH;
        }
        const uint32_t cropX = ( w - cropW ) / 2;
        const uint32_t cropY = ( h - cropH ) / 2;

        std::vector<uint8_t> out( static_cast<size_t>( kOutW ) * kOutH * 4 );
        for ( uint32_t y = 0; y < kOutH; ++y )
        {
            // Source rows this output row averages over. Integer bounds on both ends so no source
            // pixel is counted twice and none is skipped.
            const uint32_t sy0 = cropY + ( y * cropH ) / kOutH;
            const uint32_t sy1 = std::max( sy0 + 1u, cropY + ( ( y + 1 ) * cropH ) / kOutH );
            for ( uint32_t x = 0; x < kOutW; ++x )
            {
                const uint32_t sx0 = cropX + ( x * cropW ) / kOutW;
                const uint32_t sx1 = std::max( sx0 + 1u, cropX + ( ( x + 1 ) * cropW ) / kOutW );

                uint32_t accum[4] = { 0, 0, 0, 0 };
                uint32_t samples  = 0;
                for ( uint32_t sy = sy0; sy < sy1 && sy < h; ++sy )
                    for ( uint32_t sx = sx0; sx < sx1 && sx < w; ++sx )
                    {
                        const size_t at = ( static_cast<size_t>( sy ) * w + sx ) * 4;
                        for ( int c = 0; c < 4; ++c )
                            accum[c] += px[at + static_cast<size_t>( c )];
                        ++samples;
                    }
                const size_t dst = ( static_cast<size_t>( y ) * kOutW + x ) * 4;
                for ( int c = 0; c < 4; ++c )
                    out[dst + static_cast<size_t>( c )] =
                         static_cast<uint8_t>( samples != 0 ? accum[c] / samples : 0u );
            }
        }

        // The name is a CONVENTION shared with the launcher, which looks for exactly this file
        // beside the .deproj. Leading dot so it does not show up as project content.
        const std::string file = ( std::filesystem::path( projectDirectory ) / ".thumbnail.png" ).string();
        if ( !WritePngRGBA8( file, kOutW, kOutH, out.data() ) )
            return Common::MakeFormattedError<bool>( "could not write {}", file );
        LOG_INFO( "[Project] thumbnail -> {} ({}x{})", file, kOutW, kOutH );
        return BOOLSUCCESS;
    }

    namespace
    {
        // THE ONE WRITER OF A FRAME'S OWN COPY (Image2D::RecordReadbackInFrame, completed once that frame's fence
        // signalled): `shot.viewport` and every frame of a capture. @p subject names the frame in the log. Refused,
        // with the reason logged, when there is no copy or it has not completed - never a live read in its place.
        bool WriteFrameCopyPng( const std::string& path, const ShotDirector::FrameCopy* copy,
                                const std::string& subject )
        {
            if ( !copy || !copy->Readback )
            {
                LOG_ERROR( "[Shot] {} has no copy of its own image: {} ('{}')", subject,
                           !copy || copy->Refusal.empty() ? std::string( "the frame never recorded one" )
                                                          : copy->Refusal,
                           path );
                return false;
            }
            // The frame is announced as presented, but on the render task its submission may still be running:
            // wait on THAT frame's fence (UE FRHIGPUTextureReadback), never the device - as
            // ShotDirector::EndFrame.
            const auto waited = copy->Readback->Wait();
            if ( !waited.IsSuccess() )
            {
                LOG_ERROR( "[Shot] {}: the copy of its image cannot complete: {} ('{}')", subject,
                           waited.GetError(), path );
                return false;
            }
            if ( !CreateParentDirectory( path ) )
                return false;
            auto read = copy->Readback->ReadRGBA8();
            if ( !read.IsSuccess() )
            {
                LOG_ERROR( "[Shot] {}: {} ('{}')", subject, read.GetError(), path );
                return false;
            }
            const std::vector<uint8_t>& px = read.GetValue();
            const uint32_t              w  = copy->Width;
            const uint32_t              h  = copy->Height;
            if ( px.size() != static_cast<size_t>( w ) * h * 4 )
            {
                LOG_ERROR( "[Shot] {}: the copy is {} bytes, expected {}x{}x4 ('{}')", subject, px.size(), w, h,
                           path );
                return false;
            }
            const bool written = WritePngRGBA8( path, w, h, px.data() );
            LOG_INFO( "[Shot] {} -> {} ({}x{})", written ? "wrote" : "FAILED to write", path, w, h );
            return written;
        }
    } // namespace

    bool ViewportCapture::WriteViewportPng( const std::string& path, const ShotDirector::FrameCopy* copy )
    {
        return WriteFrameCopyPng( path, copy, "the viewport shot's frame" );
    }

    bool ViewportCapture::WriteShotPng( const std::string& path, const ShotDirector::RecordedFrame& frame )
    {
        return WriteFrameCopyPng(
             path, &frame.Pixels,
             std::format( "frame_{:05d} (game frame {})", frame.SequenceIndex, frame.GameFrame ) );
    }

    bool ViewportCapture::WriteSceneColorPfm( const std::string& path, const ShotDirector::RecordedFrame& frame )
    {
        const ShotDirector::FrameCopy& copy = frame.SceneColor;
        if ( !copy.Readback )
        {
            LOG_ERROR( "[Shot] game frame {} has no copy of its scene colour: {} ('{}')", frame.GameFrame,
                       copy.Refusal.empty() ? std::string( "the frame never recorded one" ) : copy.Refusal, path );
            return false;
        }
        if ( !copy.Readback->IsComplete() )
        {
            LOG_ERROR( "[Shot] game frame {}: the copy of its scene colour has not completed ('{}')",
                       frame.GameFrame, path );
            return false;
        }
        if ( !CreateParentDirectory( path ) )
            return false;
        auto bytes = copy.Readback->ReadBytes();
        if ( !bytes.IsSuccess() )
        {
            LOG_ERROR( "[Shot] scene colour readback failed: {} ('{}')", bytes.GetError(), path );
            return false;
        }
        // RGBA16F, refused otherwise when the copy was recorded (EditorLayer::CaptureFramePresented).
        const auto rgb = AbsoluteRGBFromHalfRGBA( bytes.GetValue(), copy.Width, copy.Height, frame.PreExposure );
        if ( !rgb.IsSuccess() )
        {
            LOG_ERROR( "[Shot] game frame {}: {} ('{}')", frame.GameFrame, rgb.GetError(), path );
            return false;
        }
        const bool written = WritePfmRGB32F( path, copy.Width, copy.Height, rgb.GetValue() );
        LOG_INFO( "[Shot] {} -> {} ({}x{} linear radiance, pre-exposure {} divided out)",
                  written ? "wrote" : "FAILED to write", path, copy.Width, copy.Height, frame.PreExposure );
        return written;
    }

    Common::BoolResultStr ViewportCapture::WriteViewportPfm( const std::string& path )
    {
        const auto&                   scene = m_Workspace.ActiveScene();
        const Graphic::SceneRenderer* view0 =
             scene && scene->GetViewCount() > 0 ? scene->GetViewRenderer( 0 ) : nullptr;
        if ( !view0 )
            return Common::MakeError<bool>( "the active scene has no view 0 to read the linear capture of" );

        Graphic::Renderer::GetInstance().WaitDeviceIdle();
        const auto image = view0->GetLinearCaptureImage();
        if ( !image )
            return Common::MakeError<bool>( "view 0 has made no linear capture (no frame asked for one since it "
                                            "opened; the measure and shot.viewport --hdr ask before the frame)" );
        if ( const auto format = image->GetImageSpecification().Format;
             format != ::Desert::Core::Formats::ImageFormat::RGBA16F )
            return Common::MakeFormattedError<bool>( "the linear capture is not RGBA16F (format {})",
                                                     static_cast<int>( format ) );
        auto readback = image->BeginReadbackBytes();
        if ( !readback.IsSuccess() )
            return Common::MakeFormattedError<bool>( "linear capture readback refused: {}", readback.GetError() );
        const std::shared_ptr<Graphic::ImageReadback> copy = readback.ExtractValue();
        if ( const auto waited = copy->Wait(); !waited.IsSuccess() )
            return Common::MakeFormattedError<bool>( "linear capture readback did not complete: {}",
                                                     waited.GetError() );
        const auto bytes = copy->ReadBytes();
        if ( !bytes.IsSuccess() )
            return Common::MakeFormattedError<bool>( "linear capture readback failed: {}", bytes.GetError() );
        const float preExposure = view0->GetLinearCapturePreExposure();
        const auto  rgb =
             AbsoluteRGBFromHalfRGBA( bytes.GetValue(), image->GetWidth(), image->GetHeight(), preExposure );
        if ( !rgb.IsSuccess() )
            return Common::MakeError<bool>( rgb.GetError() );
        if ( !CreateParentDirectory( path ) )
            return Common::MakeFormattedError<bool>( "could not create the directory of '{}'", path );
        if ( !WritePfmRGB32F( path, image->GetWidth(), image->GetHeight(), rgb.GetValue() ) )
            return Common::MakeFormattedError<bool>( "could not write '{}'", path );
        LOG_INFO( "[Shot] wrote -> {} ({}x{} linear radiance, pre-exposure {} divided out)", path,
                  image->GetWidth(), image->GetHeight(), preExposure );
        return BOOLSUCCESS;
    }

    // The record half of a window capture, on the frame the control channel's gate named (see
    // ControlService::RecordWindowCaptureIfDue): a swapchain image may only be touched between acquire and
    // present. On the render task, behind the frame's interface.
    void ViewportCapture::RecordWindowCapture( const uint64_t frame )
    {
        auto swapChain = EngineContext::GetInstance().GetWindow()->GetWindowSwapChain();
        WindowCaptureRecord record{ .Frame = frame };
        if ( !swapChain )
            record.Error = "there is no window swap chain to capture the presented frame from.";
        // ONE COPY AT A TIME, AND THE EARLIER FRAME KEEPS IT. With GameRenderPipelining this frame is built before
        // the previous one is announced, so the previous frame's copy may still wait for its judgement: that copy
        // is the one a discharge on the previous frame will collect. This frame records nothing - it is not a
        // refusal, the frame simply holds no capture and cannot be the answer (PendingWork::WindowCapture).
        else if ( swapChain->HasPendingFrameCapture() )
            return;
        else if ( const auto recorded = swapChain->RecordFrameCapture(); !recorded )
            record.Error = recorded.GetError();
        else
            record.InFlight = true;

        const std::scoped_lock lock( m_WindowRecordLock );
        m_WindowRecord = std::move( record );
    }

    ViewportCapture::WindowCaptureRecord ViewportCapture::WindowRecord() const
    {
        const std::scoped_lock lock( m_WindowRecordLock );
        return m_WindowRecord;
    }

    bool ViewportCapture::WindowCaptureRecordedFor( const uint64_t frame ) const
    {
        return WindowRecord().Frame == frame;
    }

    void ViewportCapture::DiscardWindowCapture( const uint64_t frame )
    {
        const WindowCaptureRecord record = WindowRecord();
        if ( record.Frame != frame || !record.InFlight )
            return;
        // The slot is this frame's copy, so no record half touches the swapchain until it is released; joined
        // anyway, because the device-idle wait below must not race a submit on the render task.
        ::Desert::Engine::RenderTask::Get().Join();
        Graphic::Renderer::GetInstance().WaitDeviceIdle();
        if ( auto swapChain = EngineContext::GetInstance().GetWindow()->GetWindowSwapChain() )
            swapChain->DiscardFrameCapture();
        const std::scoped_lock lock( m_WindowRecordLock );
        m_WindowRecord.InFlight = false;
    }

    bool ViewportCapture::BeginWindowPng( const std::string& path, const uint64_t frame, WindowPngWrite& out,
                                          std::string& outError )
    {
        // THE WHOLE EDITOR, INTERFACE INCLUDED — which is what WriteViewportPng next door cannot do and
        // never could. That one reads the scene's own final image; ImGui is recorded into the SWAPCHAIN
        // render pass, so no capture this engine took before this existed held a single pixel of a panel,
        // a menu or a dialog. It is why proving anything about the interface meant photographing the
        // window from outside the process, by PID.
        //
        // This is the second half of the capture: the copy was recorded into this frame's command buffer
        // by RecordWindowCaptureIfDue, and the bytes are collected here, once the present that carried it
        // has gone out. The copy is recorded on the render task, behind the frame's interface (see there): the
        // frame's jobs - the copy, the submit, the present - are joined first, so the error and the staging
        // buffer read below are the ones that job left (UE: FlushRenderingCommands before a screenshot is read).
        const auto joinStart = std::chrono::steady_clock::now();
        ::Desert::Engine::RenderTask::Get().Join();
        const auto                joinEnd = std::chrono::steady_clock::now();
        const WindowCaptureRecord record  = WindowRecord();
        if ( record.Frame != frame )
        {
            outError = std::format( "frame {} was judged without a capture of its own (the last one recorded is "
                                    "frame {}); the gate admits a shot frame only with its copy.",
                                    frame, record.Frame );
            return false;
        }
        if ( !record.Error.empty() )
        {
            outError = record.Error;
            return false;
        }

        auto swapChain = EngineContext::GetInstance().GetWindow()->GetWindowSwapChain();
        if ( !swapChain )
        {
            outError = "there is no window swap chain to collect the captured frame from.";
            return false;
        }

        const std::filesystem::path file = std::filesystem::path( path );
        if ( file.has_parent_path() && !file.parent_path().empty() )
        {
            std::error_code ec;
            std::filesystem::create_directories( file.parent_path(), ec );
            if ( ec && !std::filesystem::exists( file.parent_path() ) )
            {
                outError = std::format( "could not create '{}': {}", file.parent_path().string(), ec.message() );
                return false;
            }
        }

        // The copy was submitted with this frame. NOTHING ON THE FRAME WAITS FOR IT (WQH p3; the device idle wait
        // here was 126-282 ms of the shot's frame): the detach queues a fence behind the frame, the worker waits
        // that fence, then reads the staging out (~0.3-0.6 s of a 4112x2580 window: readback memory reads slowly
        // on the CPU), packs it to RGBA8 (~0.85 s) and encodes it; the staging is released on the game thread once
        // the worker is done (FinishWindowPng). UE: FRHIGPUTextureReadback - enqueue the copy, read once IsReady.
        const auto collectStart  = std::chrono::steady_clock::now();
        const auto readbackStart = collectStart;
        auto       captured      = swapChain->TakeCapturedFrameTicket();
        {
            // Collected: TakeCapturedFrameTicket takes or releases the staging on every path. A return above leaves the copy
            // in flight, and the frame's announcement discards it (ControlService::OnFramePresented).
            const std::scoped_lock lock( m_WindowRecordLock );
            m_WindowRecord.InFlight = false;
        }
        if ( !captured )
        {
            outError = captured.GetError();
            return false;
        }
        const uint32_t width  = captured.GetValue().Width;
        const uint32_t height = captured.GetValue().Height;
        out.Source            = swapChain;
        out.Ticket            = captured.GetValue();

        // WQH (11-22): the PNG encode of a 4112x2580 window was the whole frame's cost - seconds on the game
        // thread, the "worst frame" the profiler showed after every scenario step that took a shot. The bytes
        // are now the worker's: the frame pays the device wait and the readback, the reply waits for the file.
        out.Path      = path;
        out.Width     = width;
        out.Height    = height;
        out.Started   = std::chrono::steady_clock::now();
        out.JoinMs    = std::chrono::duration<double, std::milli>( joinEnd - joinStart ).count();
        out.WaitMs    = std::chrono::duration<double, std::milli>( readbackStart - collectStart ).count();
        out.CollectMs = std::chrono::duration<double, std::milli>( out.Started - readbackStart ).count();
        out.Encode    = Common::JobSystem::Get().Async(
             [path, width, height, source = out.Source.get(), ticket = out.Ticket]() noexcept -> std::string
             {
                 const auto rgba = source->ResolveCapturedFrame( ticket );
                 if ( !rgba )
                     return rgba.GetError();
                 if ( WritePngRGBA8( path, width, height, rgba.GetValue().data() ) )
                     return {};
                 return std::format( "stb_image_write refused to write '{}'.", path );
             } );
        // The peak is the renderer's measurement of THIS frame: read now, not when the worker is done.
        LogHdrRenditionPeak();
        return true;
    }

    std::string ViewportCapture::FinishWindowPng( WindowPngWrite& write ) const
    {
        std::string error = write.Encode.get();
        // The worker is done reading the staging: it goes to the allocator's deferred deletion.
        write.Source->ReleaseCapturedFrame( write.Ticket );
        if ( !error.empty() )
            return error;
        const double encodeMs =
             std::chrono::duration<double, std::milli>( std::chrono::steady_clock::now() - write.Started ).count();
        LOG_INFO( "[Control] wrote the presented frame (editor and interface) -> {} ({}x{}); on the frame "
                  "{:.1f} ms (render task join {:.1f} ms, device wait {:.1f} ms, staging detach + fence {:.1f} ms), GPU "
                  "fence wait + staging read + RGBA8 pack + PNG encode + write on a worker {:.1f} ms",
                  write.Path, write.Width, write.Height, write.JoinMs + write.WaitMs + write.CollectMs,
                  write.JoinMs, write.WaitMs, write.CollectMs, encodeMs );
        return {};
    }

    void ViewportCapture::LogHdrRenditionPeak()
    {
        // HDR-OUTPUT p3/p4: the HDR transform of the captured frame (view 0), measured by the renderer.
        const auto* scene = m_Workspace.ActiveScene().get();
        if ( const Graphic::SceneRenderer* renderer = scene ? scene->GetViewRenderer( 0 ) : nullptr )
            renderer->LogHdrRenditionPeak();
        else if ( Graphic::SdrCaptureRenditionRequested() && Graphic::CurrentDisplayOutput().IsHDR() )
            LOG_ERROR( "[Display] the HDR output's capture has no view 0: no HDR rendition, no peak" );
    }
} // namespace Desert::Editor
