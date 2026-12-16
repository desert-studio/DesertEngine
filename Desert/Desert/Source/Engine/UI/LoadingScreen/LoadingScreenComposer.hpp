#pragma once

// LoadingScreenComposer - the Active Object that turns one Project::LoadingScreenSettings into pictures.
//
// The art decode (two BC images + the font file) and every compose run on workers at JobPriority::High (a
// visible screen waits on them); the owner (the main thread) only asks and polls. The backdrop (the state-free
// layer, LoadingScreenBackdrop) is composed once per screen and size and kept; a tip or stage change is an
// overlay job over it. One job runs at a time and only the newest request is kept, so a stage line that changes
// faster than a compose never queues work. The pictures are shared_ptr<const>, handed to every painter of the
// same frame (the platform cover, the Render2D painter) unchanged.

#include <Engine/UI/LoadingScreen/LoadingScreenPicture.hpp>

#include <Common/Core/JobSystem.hpp>

#include <cstdint>
#include <filesystem>
#include <future>
#include <memory>
#include <optional>

namespace Desert::UI
{
    class LoadingScreenComposer
    {
    public:
        /// @p assetsRoot resolves the `assets:` art keys; @p fontFile is the tip and stage face (Roboto).
        LoadingScreenComposer( Common::JobSystem& jobs, std::filesystem::path assetsRoot,
                               std::filesystem::path fontFile );
        /// Waits for the jobs it started: they read the art this object owns.
        ~LoadingScreenComposer();

        LoadingScreenComposer( const LoadingScreenComposer& )            = delete;
        LoadingScreenComposer& operator=( const LoadingScreenComposer& ) = delete;

        /// The screen to compose from now on. A change decodes the art again (on a worker) and drops the
        /// pending request's picture key, so the next Request recomposes.
        void SetSettings( const Project::LoadingScreenSettings& settings );
        [[nodiscard]] const Project::LoadingScreenSettings& Settings() const
        {
            return m_Settings;
        }

        /// The picture wanted now. A request equal to the last composed one is no work.
        void Request( uint32_t width, uint32_t height, const LoadingScreenState& state );

        /// Main thread, once per tick: collects finished jobs, starts the next compose, and returns the newest
        /// picture finished since the last call (null when there is none).
        [[nodiscard]] std::shared_ptr<const LoadingScreenPicture> Poll();

    private:
        struct Key
        {
            uint32_t           Width = 0, Height = 0;
            LoadingScreenState State;
            uint64_t           Generation = 0;
        };
        [[nodiscard]] static bool Same( const Key& a, const Key& b );

        /// What a backdrop depends on: the screen (its settings generation) and the size, never the state.
        struct BackdropKey
        {
            uint64_t Generation = 0;
            uint32_t Width = 0, Height = 0;

            bool operator==( const BackdropKey& ) const = default;
        };

        Common::JobSystem&    m_Jobs;
        std::filesystem::path m_AssetsRoot;
        std::filesystem::path m_FontFile;

        Project::LoadingScreenSettings m_Settings;
        uint64_t                       m_Generation  = 0; ///< bumps with every SetSettings
        bool                           m_HasSettings = false;

        std::shared_ptr<const LoadingScreenArt>              m_Art; ///< of m_ArtGeneration
        uint64_t                                             m_ArtGeneration = 0;
        std::future<std::shared_ptr<const LoadingScreenArt>> m_ArtJob;
        uint64_t                                             m_ArtJobGeneration = 0;

        std::shared_ptr<const LoadingScreenBackdrop> m_Backdrop; ///< of m_BackdropKey
        BackdropKey                                  m_BackdropKey;
        std::future<LoadingScreenBackdrop>           m_BackdropJob;
        BackdropKey                                  m_BackdropJobKey;

        std::optional<Key>                m_Wanted;
        std::optional<Key>                m_Composed;   ///< the key of the last overlay started
        std::future<LoadingScreenPicture> m_ComposeJob; ///< the overlay over m_Backdrop
        uint64_t                          m_Revision = 0;
    };
} // namespace Desert::UI
