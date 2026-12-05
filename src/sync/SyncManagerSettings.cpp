#include <Geode/Geode.hpp>
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <sstream>
#include "SyncManager.hpp"
#include "../network/NetworkManager.hpp"
#include "../network/Packets.hpp"

extern NetworkManager* g_network;
extern bool g_isHost;

std::string SyncManager::extractSettingsString() {
    auto editor = getEditorLayer();
    if (!editor || !editor->m_levelSettings) return "";

    auto settings = editor->m_levelSettings;
    std::ostringstream saveString;
    saveString << "kA2," << settings->m_startMode
        << ",kA4," << static_cast<int>(settings->m_startSpeed)
        << ",kA3," << settings->m_startMini
        << ",kA8," << settings->m_startDual
        << ",kA10," << settings->m_twoPlayerMode
        << ",kA11," << settings->m_isFlipped
        << ",kA13," << std::to_string(settings->m_songOffset);
    return saveString.str();
}

bool SyncManager::isPopupBlockingLevelSettings() {
    auto scene = CCDirector::sharedDirector()->getRunningScene();
    if (!scene) return false;

    if (auto transition = typeinfo_cast<CCTransitionScene*>(scene)) {
        scene = transition->m_pInScene ? transition->m_pInScene : scene;
    }

    for (auto child : CCArrayExt<CCNode*>(scene->getChildren())) {
        if (typeinfo_cast<FLAlertLayer*>(child)) return true;
        if (typeinfo_cast<GJDropDownLayer*>(child)) return true;
    }

    return false;
}

void SyncManager::onRemoteLevelSettingsChanged(const LevelSettingsPacket& packet) {
    if (g_isHost) return;

    if (isPopupBlockingLevelSettings()) {
        m_pendingLevelSettings = packet;
        m_hasPendingLevelSettings = true;
        return;
    }

    applyLevelSettings(packet);
}

void SyncManager::processPendingLevelSettings() {
    if (!m_hasPendingLevelSettings) return;
    if (isPopupBlockingLevelSettings()) return;

    m_hasPendingLevelSettings = false;
    applyLevelSettings(m_pendingLevelSettings);
}

void SyncManager::applyLevelSettings(const LevelSettingsPacket& settings) {
    auto editor = getEditorLayer();
    if (!editor) return;

    m_applyingRemoteChanges = true;

    std::string saveStr(settings.settingsString, settings.settingsLength);

    if (!saveStr.empty() && editor->m_levelSettings) {
        auto* newSettings = LevelSettingsObject::objectFromString(saveStr);
        if (newSettings) {
            editor->m_levelString = saveStr;

            editor->m_levelSettings->m_startMode = newSettings->m_startMode;
            editor->m_levelSettings->m_startSpeed = newSettings->m_startSpeed;
            editor->m_levelSettings->m_startMini = newSettings->m_startMini;
            editor->m_levelSettings->m_startDual = newSettings->m_startDual;
            editor->m_levelSettings->m_twoPlayerMode = newSettings->m_twoPlayerMode;
            editor->m_levelSettings->m_isFlipped = newSettings->m_isFlipped;
            editor->m_levelSettings->m_songOffset = newSettings->m_songOffset;

            editor->updateOptions();
        }
    }

    if (editor->m_level) {
        bool songChanged = (editor->m_level->m_songID != settings.songID
            || editor->m_level->m_audioTrack != settings.audioTrack);
        editor->m_level->m_audioTrack = settings.audioTrack;
        editor->m_level->m_songID = settings.songID;
        editor->m_level->m_levelLength = settings.levelLength;

        if (songChanged) {
            if (settings.songID > 0) {
                if (!MusicDownloadManager::sharedState()->isSongDownloaded(settings.songID)) {
                    geode::Notification::create("Downloading song", geode::NotificationIcon::Info)->show();
                    MusicDownloadManager::sharedState()->downloadCustomSong(settings.songID);
                }
            }

            auto* engine = FMODAudioEngine::sharedEngine();
            engine->stopAllMusic(false);
        }
    }

    editor->levelSettingsUpdated();

    m_applyingRemoteChanges = false;
}

void SyncManager::onLocalLevelSettingsChanged() {
    auto editorLayer = LevelEditorLayer::get();
    if (!editorLayer || !editorLayer->m_levelSettings) return;

    LevelSettingsPacket packet;
    packet.header.type = PacketType::LEVEL_SETTINGS;
    packet.header.timestamp = getCurrentTimestamp();
    packet.header.senderID = g_network->getPeerID();

    std::string settingsStr = extractSettingsString();
    packet.settingsLength = (uint32_t)std::min(settingsStr.size(), sizeof(packet.settingsString) - 1);
    memcpy(packet.settingsString, settingsStr.c_str(), packet.settingsLength);
    packet.settingsString[packet.settingsLength] = '\0';

    packet.audioTrack = 0;
    packet.songID = 0;
    packet.levelLength = 0;
    if (editorLayer->m_level) {
        packet.audioTrack = editorLayer->m_level->m_audioTrack;
        packet.songID = editorLayer->m_level->m_songID;
        packet.levelLength = editorLayer->m_level->m_levelLength;
    }

    g_network->sendPacket(&packet, sizeof(packet));
}
