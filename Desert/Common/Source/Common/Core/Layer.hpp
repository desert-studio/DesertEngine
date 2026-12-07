#pragma once

#include <functional>

#include <Common/Core/Events/EventTree.hpp>
#include <Common/Core/Timestep.hpp>
#include <Common/Core/ResultStr.hpp>

#include <string>

namespace Common
{
    class Layer
    {
    public:
        Layer( const std::string& name = "DebugName" );
        virtual ~Layer()
        {
        }

        [[nodiscard]] virtual Common::BoolResultStr OnAttach()                             = 0;
        [[nodiscard]] virtual Common::BoolResultStr OnDetach()                             = 0;
        [[nodiscard]] virtual Common::BoolResultStr OnUpdate( const Common::Timestep& ts ) = 0;

        /**
         * @brief The loop's tick while the application's BOOT COVER is held (Engine/Core/BootCover.hpp): no frame
         *        is begun, recorded or presented, and this runs INSTEAD of OnUpdate/OnUIRender.
         *
         * The platform paints the authored loading screen meanwhile; a layer advances its own start here (a
         * sliced boot) and, once it can present that screen through the swapchain itself, releases the cover in
         * this call, so the loop runs a whole frame in the same iteration and the first present is that screen.
         * A layer with nothing to start keeps the default.
         */
        virtual void OnCoverTick()
        {
        }

        /**
         * @brief THE per-frame interface hook, run after every layer's OnUpdate and before the frame is
         *        submitted. What a layer draws in it is the layer's own business.
         *
         * IT WAS CALLED `OnImGuiRender`, AND THE NAME WAS A LIE IN THE SHIPPED PRODUCT. There are two
         * implementations. `EditorLayer` records Dear ImGui into the swapchain pass; `RuntimeLayer` opens
         * that pass itself and draws the game's UI canvas and splash with the engine's own Render2D
         * batcher — no ImGui anywhere in the process. The runtime's override used to carry a comment
         * apologising for the name; the name is fixed instead, so there is nothing left to apologise for.
         *
         * ONE HOOK, NOT TWO. A second per-frame UI callback ("OnEditorUI" beside "OnGameUI") would be a
         * second source of truth for "when in the frame the interface is recorded", and the ordering
         * between them would be a property of Application::Run that nothing states.
         */
        [[nodiscard]] virtual Common::BoolResultStr OnUIRender() = 0;

        /**
         * @brief The frame is SUBMITTED AND PRESENTED. Called once per iteration, after the swapchain
         *        image has gone out; a no-op unless a layer needs that exact instant.
         *
         * WHY THE INSTANT IS WORTH A CALLBACK. Everything else in the loop happens while the frame is
         * still being built: OnUpdate renders the scene into an offscreen image, OnUIRender records the
         * interface into the swapchain render pass, and neither has been submitted yet. There is exactly
         * one point at which "the picture the user is looking at" exists as bytes on the device, and it is
         * after PresentFinalImage — which is where this runs.
         *
         * That is what the editor's control channel reads back for a full-window capture (the scene's own
         * final image holds no interface at all: ImGui draws into the swapchain, VulkanImGuiLayer::End), and
         * it is where the channel releases a reply, so that a reply provably follows a frame that already
         * reflects the command it answers.
         *
         * The alternative was to remember the swapchain buffer index at the end of OnUIRender and read
         * it back at the top of the next OnUpdate — which works only as long as the acquire/present index
         * bookkeeping keeps behaving as it does today, with three frames in flight. A callback at the point
         * itself states the requirement instead of depending on it.
         */
        virtual void OnFramePresented()
        {
        }

        /**
         * What OnFramePresented needs of THIS frame, captured on the game thread at its end (Application::Run,
         * OVERLAP-ON-1); the notification runs once the frame is out, which may be after the next update began.
         * The default captures nothing and calls OnFramePresented then; a layer whose notification reads
         * per-update state (the serial that built the frame, a shot record) captures it by value here.
         * The capture runs BEFORE the frame's submit and present are enqueued, IN BOTH MODES (OVERLAP-ON-5), so a
         * job the layer enqueues here under RenderTask::FrameOwner runs in this frame's own order, after its views
         * and before "Frame: Submit/Present" (inline in serial mode): what a frame reports about itself is read
         * there, not at the notification. @p handedOver: the frame goes to the render task, so the notification
         * runs at a later frame boundary; otherwise right after the inline present.
         * An empty function: nothing to announce.
         */
        virtual std::function<void()> CaptureFramePresented( [[maybe_unused]] bool handedOver )
        {
            return [this] { OnFramePresented(); };
        }

        inline const std::string& GetName()
        {
            return m_Name;
        }

        void JoinEvents( EventNodeLink link )
        {
            m_EventNode = std::move( link );
        }
        [[nodiscard]] EventTree* Events() const
        {
            return m_EventNode.Tree();
        }
        [[nodiscard]] EventNodeId EventNode() const
        {
            return m_EventNode.Id();
        }

    private:
        std::string   m_Name;
        EventNodeLink m_EventNode;
    };
} // namespace Common