#pragma once

#include <Editor/Widgets/UIHelper/ImGuiUI.hpp>

#include <Engine/UI/LoadingScreen/LoadingScreenPicture.hpp>
#include <Projects/LoadingScreenSettings.hpp>

#include <cstdint>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace Desert::Assets
{
    class AssetManager;
}

namespace Desert::Editor
{
    // What one Draw of the editor did to the settings it was given.
    struct LoadingScreenEdit
    {
        bool Changed  = false; ///< the value was written this frame
        bool Finished = false; ///< an edit ended this frame (a field left, a pick, a button): the commit point
        /// With Finished: the value before the edit began - the undo entry's "before".
        std::optional<::Desert::Project::LoadingScreenSettings> Before;
    };

    // UE's Default Loading Screen details, as ONE widget over Project::LoadingScreenSettings: Project Settings
    // edits the project default with it, World Settings a scene's override. The fields are the struct's; the
    // preview is the Runtime's own picture - Desert::UI::ComposeLoadingScreen on a JobSystem worker whenever the
    // settings, the tip or the stage toggle change, uploaded as an ImGui texture on the main thread, with the
    // moving part (bar / spinner) drawn from LoadingScreenMotion over the same layout rects every painter uses.
    class LoadingScreenEditor
    {
    public:
        LoadingScreenEditor();

        /// Draws the fields of @p settings and writes the edits into it. @p assets resolves (and imports on
        /// demand) a texture dropped from the Content Browser; null = only already imported .detex are taken.
        LoadingScreenEdit Draw( ::Desert::Project::LoadingScreenSettings& settings,
                                ::Desert::Assets::AssetManager*           assets );

        /// The live 16:9 preview of @p settings (read only), with the "Development stage" toggle.
        void DrawPreview( const ::Desert::Project::LoadingScreenSettings& settings );

    private:
        // What one compose job hands back to the main thread.
        struct Composed
        {
            ::Desert::UI::LoadingScreenPicture              Picture;
            std::shared_ptr<const ::Desert::UI::LoadingArt> Background;
            std::shared_ptr<const ::Desert::UI::LoadingArt> Logo;
            ::Desert::Project::LoadingArtRef                BackgroundRef;
            ::Desert::Project::LoadingArtRef                LogoRef;
            std::shared_ptr<const std::vector<uint8_t>>     Font;
            std::string                                     Problem; ///< a decode or font read that failed
        };

        void DrawArtSlot( const char* label, const char* tooltip, ::Desert::Project::LoadingArtRef& ref,
                          ::Desert::Assets::AssetManager* assets, LoadingScreenEdit& edit );
        void PollCompose();
        void RequestCompose( const ::Desert::Project::LoadingScreenSettings& settings, uint32_t tipIndex );

        UI::UIHelper m_UIHelper;

        // The edit in progress: set by the first write of a gesture, ended when no item is active any more.
        bool                                     m_Editing = false;
        ::Desert::Project::LoadingScreenSettings m_Before;
        std::string                              m_PickProblem; ///< the last refused pick or drop

        // The composed preview and what it was composed for.
        std::optional<std::future<Composed>>                    m_Job;
        std::optional<::Desert::Project::LoadingScreenSettings> m_ComposedFor;
        uint32_t                                                m_ComposedTip         = 0;
        bool                                                    m_ComposedDevelopment = false;
        uint64_t                                                m_Revision            = 0;
        ::Desert::UI::LoadingScreenLayout                       m_Layout;
        std::shared_ptr<Graphic::Image2D>                       m_Image;
        std::string                                             m_ComposeProblem;

        // Decoded art and the font, kept between composes: a recompose decodes only a changed reference.
        std::shared_ptr<const ::Desert::UI::LoadingArt> m_Background;
        std::shared_ptr<const ::Desert::UI::LoadingArt> m_Logo;
        ::Desert::Project::LoadingArtRef                m_BackgroundRef;
        ::Desert::Project::LoadingArtRef                m_LogoRef;
        std::shared_ptr<const std::vector<uint8_t>>     m_Font;

        bool m_Development = true; ///< the preview shows the stage line as a Development build would
    };
} // namespace Desert::Editor
