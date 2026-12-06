#include <Geode/Geode.hpp>
#include <algorithm>
#include <cstddef>
#include <cstring>
#include "SyncManager.hpp"
#include "../network/NetworkManager.hpp"
#include "../network/Packets.hpp"
#include "../utils/MouseTooltip.hpp"

extern NetworkManager* g_network;
extern bool g_isHost;
extern bool g_isPlaytesting;

static void kickPeer(uint32_t peerID, const char* reason) {
    KickPacket kick;
    kick.header.type = PacketType::KICK_USER;
    kick.header.timestamp = getCurrentTimestamp();
    kick.header.senderID = g_network->getPeerID();
    kick.userToKick = peerID;
    strncpy(kick.kickReason, reason, 127);
    kick.kickReason[127] = '\0';
    g_network->sendPacketToPeer(peerID, &kick, sizeof(kick));
}

SyncManager::SyncManager() : m_objectCounter(0) {
    m_userID = g_network->getPeerID();

    g_network->setOnRecive([this](const uint8_t* data, size_t size){
        this->handlePacket(data, size);
    });
}

std::string SyncManager::generateUID() {
    return std::to_string(m_userID) + "_" + std::to_string(m_objectCounter++);
}

void SyncManager::trackObject(const std::string& uid, GameObject* obj){
    m_syncedObjects[uid] = obj;
    m_objectToUID[obj] = uid;
}

void SyncManager::untrackObject(const std::string& uid){
    auto thing = m_syncedObjects.find(uid);
    if (thing != m_syncedObjects.end()){
        m_objectToUID.erase(thing->second);
        m_syncedObjects.erase(thing);
    }
}

GameObject* SyncManager::createAndDiffObjectFromString(LevelEditorLayer* editor, const std::string& objString){
    if (!editor) return nullptr;

    std::unordered_set<GameObject*> before;
    if (editor->m_objects) {
        before.reserve(editor->m_objects->count());
        for (int i = 0; i < editor->m_objects->count(); i++) {
            before.insert(static_cast<GameObject*>(editor->m_objects->objectAtIndex(i)));
        }
    }

    editor->createObjectsFromString(objString, false, true);

    if (!editor->m_objects) return nullptr;
    for (int i = 0; i < editor->m_objects->count(); i++) {
        auto obj = static_cast<GameObject*>(editor->m_objects->objectAtIndex(i));
        if (before.find(obj) == before.end()) {
            return obj;
        }
    }
    return nullptr;
}

bool SyncManager::isTrackedObject(GameObject* obj){
    return m_objectToUID.find(obj) != m_objectToUID.end();
}

std::string SyncManager::getObjectUid(GameObject* obj){
    auto thing = m_objectToUID.find(obj);
    if (thing != m_objectToUID.end()){
        return thing->second;
    }else{
        return "";
    }
}

LevelEditorLayer* SyncManager::getEditorLayer(){
    auto scene = CCDirector::sharedDirector()->getRunningScene();
    if (!scene) return nullptr;
    
    return scene->getChildByType<LevelEditorLayer>(0);
}

void SyncManager::sendObjectPackets(PacketType type, const std::string& uid, const std::string& objString) {
    const size_t chunkSize = sizeof(ObjectStringPacket::objectString);
    uint32_t chunkIndex = 0;
    size_t offset = 0;

    while (offset < objString.size() || chunkIndex == 0) {
        size_t remaining = objString.size() - offset;
        size_t thisChunkLen = std::min(remaining, chunkSize);
        bool hasMore = (offset + thisChunkLen) < objString.size();

        ObjectStringPacket packet;
        packet.header.type = type;
        packet.header.timestamp = getCurrentTimestamp();
        packet.header.senderID = g_network->getPeerID();
        strncpy(packet.uid, uid.c_str(), 31);
        packet.uid[31] = '\0';
        packet.chunkIndex = chunkIndex;
        packet.chunkLength = (uint32_t)thisChunkLen;
        packet.hasMore = hasMore;
        memcpy(packet.objectString, objString.c_str() + offset, thisChunkLen);
        if (thisChunkLen < chunkSize) packet.objectString[thisChunkLen] = '\0';

        g_network->sendPacket(&packet, offsetof(ObjectStringPacket, objectString) + thisChunkLen);

        offset += thisChunkLen;
        chunkIndex++;

        if (!hasMore) break;
    }
}

void SyncManager::onLocalObjectAdded(GameObject* obj) {
    std::string uid = generateUID();
    trackObject(uid, obj);
    m_localObjects.insert(obj);
    
    auto editor = getEditorLayer();
    std::string objString = obj->getSaveString(editor);
    
    sendObjectPackets(PacketType::OBJECT_ADD, uid, objString);
}


void SyncManager::onLocalObjectDestroyed(GameObject* obj) {
    if (!isTrackedObject(obj)) return;
    
    std::string uid = getObjectUid(obj);
    
    for (auto& [userId, highlights] : m_remoteSelectionHighlights) {
        highlights.erase(std::remove_if(highlights.begin(), highlights.end(), [obj](CCSprite* sprite){
            return sprite && sprite->getParent() == obj;
        }), highlights.end());
    }
    MouseTooltip::get()->unregisterRegion(obj);

    ObjectDeletePacket packet;
    packet.header.type = PacketType::OBJECT_DELETE;
    packet.header.timestamp = getCurrentTimestamp();
    packet.header.senderID = g_network->getPeerID();
    strncpy(packet.uid, uid.c_str(), 31);
    packet.uid[31] = '\0';
    
    g_network->sendPacket(&packet, sizeof(packet));
    m_localObjects.erase(obj);
    untrackObject(uid);
}

void SyncManager::onLocalObjectModified(GameObject* obj) {
    if (!isTrackedObject(obj)) return;
    
    std::string uid = getObjectUid(obj);
    
    auto editor = getEditorLayer();
    std::string objString = obj->getSaveString(editor);
    
    sendObjectPackets(PacketType::OBJECT_UPDATE, uid, objString);
}

void SyncManager::onRemoteObjectAdded(const std::string& uid, const std::string& objString) {
    auto editor = getEditorLayer();
    if (!editor) {
        log::error("no editor layer!");
        return;
    }
    
    m_applyingRemoteChanges = true;

    GameObject* newObj = createAndDiffObjectFromString(editor, objString);

    if (newObj) {
        trackObject(uid, newObj);
        log::info("created object: {}", uid);
    } else {
        log::error("object creation failed for uid: {}", uid);
    }

    m_applyingRemoteChanges = false;
}

void SyncManager::onRemoteObjectDestroyed(const ObjectDeletePacket& packet) {
    auto it = m_syncedObjects.find(packet.uid);
    if (it == m_syncedObjects.end()) return;
    
    auto editor = getEditorLayer();
    if (!editor) return;
    
    GameObject* obj = it->second;

    for (auto& [userId, highlights] : m_remoteSelectionHighlights) {
        highlights.erase(std::remove_if(highlights.begin(), highlights.end(), [obj](CCSprite* sprite){
            return sprite && sprite->getParent() == obj;
        }), highlights.end());
    }
    MouseTooltip::get()->unregisterRegion(obj);

    m_localObjects.erase(obj);
    untrackObject(packet.uid);
    
    m_applyingRemoteChanges = true;
    if (editor->m_editorUI) {
        if (editor->m_editorUI->m_selectedObject == obj) {
            editor->m_editorUI->m_selectedObject = nullptr;
        }
        if (editor->m_editorUI->m_selectedObjects && editor->m_editorUI->m_selectedObjects->containsObject(obj)) {
            editor->m_editorUI->deselectObject(obj);
            editor->m_editorUI->m_selectedObjects->removeObject(obj);
        }
    }
    if (editor->m_objects && editor->m_objects->containsObject(obj)) {
        editor->removeObject(obj, false);
    }
    m_applyingRemoteChanges = false;
}

void SyncManager::onRemoteObjectModified(const std::string& uid, const std::string& objString) {
    auto it = m_syncedObjects.find(uid);
    
    if (it == m_syncedObjects.end()) return;
    
    GameObject* oldObj = it->second;
    if (!oldObj) return;

    auto editor = getEditorLayer();
    if (!editor || !editor->m_objects) return;
    
    m_applyingRemoteChanges = true;

    for (auto& [userId, highlights] : m_remoteSelectionHighlights) {
        highlights.erase(std::remove_if(highlights.begin(), highlights.end(), [oldObj](CCSprite* sprite){
            return sprite && sprite->getParent() == oldObj;
        }), highlights.end());
    }
    MouseTooltip::get()->unregisterRegion(oldObj);

    m_localObjects.erase(oldObj);
    if (editor->m_editorUI) {
        if (editor->m_editorUI->m_selectedObject == oldObj) {
            editor->m_editorUI->m_selectedObject = nullptr;
        }
        if (editor->m_editorUI->m_selectedObjects && editor->m_editorUI->m_selectedObjects->containsObject(oldObj)) {
            editor->m_editorUI->deselectObject(oldObj);
            editor->m_editorUI->m_selectedObjects->removeObject(oldObj);
        }
    }
    if (editor->m_objects->containsObject(oldObj)) {
        editor->removeObject(oldObj, false);
    }
    untrackObject(uid);

    GameObject* newObj = createAndDiffObjectFromString(editor, objString);

    if (newObj) {
        trackObject(uid, newObj);
    } else {
        log::error("object update failed for uid: {}", uid);
    }
    
    m_applyingRemoteChanges = false;
}

void SyncManager::sendFullState(uint32_t targetPeerID) {
    auto editor = getEditorLayer();
    if (!editor) {
        log::warn("no editor layer {}", targetPeerID);
        return;
    }

    auto allObjects = editor->m_objects;
    if (!allObjects) {
        log::warn("editor has no objects array {}", targetPeerID);
        return;
    }

    log::info("sending {} objects to peer {}", allObjects->count(), targetPeerID);

    for (int i = 0; i < allObjects->count(); i++) {
        auto obj = static_cast<GameObject*>(allObjects->objectAtIndex(i));

        if (!isTrackedObject(obj)) {
            std::string uid = generateUID();
            trackObject(uid, obj);
        }

        std::string objString = obj->getSaveString(editor);
        std::string uid = getObjectUid(obj);

        const size_t chunkSize = sizeof(ObjectStringPacket::objectString);
        uint32_t chunkIndex = 0;
        size_t offset = 0;

        while (offset < objString.size() || chunkIndex == 0) {
            size_t remaining = objString.size() - offset;
            size_t thisChunkLen = std::min(remaining, chunkSize);
            bool hasMore = (offset + thisChunkLen) < objString.size();

            ObjectStringPacket pkt;
            pkt.header.type = PacketType::OBJECT_ADD;
            pkt.header.timestamp = getCurrentTimestamp();
            pkt.header.senderID = g_network->getPeerID();
            strncpy(pkt.uid, uid.c_str(), 31);
            pkt.uid[31] = '\0';
            pkt.chunkIndex = chunkIndex;
            pkt.chunkLength = (uint32_t)thisChunkLen;
            pkt.hasMore = hasMore;
            memcpy(pkt.objectString, objString.c_str() + offset, thisChunkLen);
            if (thisChunkLen < chunkSize) pkt.objectString[thisChunkLen] = '\0';

            g_network->sendPacketToPeer(targetPeerID, &pkt, offsetof(ObjectStringPacket, objectString) + thisChunkLen);

            offset += thisChunkLen;
            chunkIndex++;
            if (!hasMore) break;
        }

    }

    sendAllColors(targetPeerID);
    onLocalLevelSettingsChanged();

    FullSyncEndPacket endPkt;
    endPkt.header.type = PacketType::FULL_SYNC_END;
    endPkt.header.timestamp = getCurrentTimestamp();
    endPkt.header.senderID = g_network->getPeerID();
    g_network->sendPacketToPeer(targetPeerID, &endPkt, sizeof(endPkt));

    log::info("Sent full state ({} objects) to peer {}", allObjects->count(), targetPeerID);
}

void SyncManager::handlePacket(const uint8_t* data, size_t size) {
    if (size < sizeof(PacketHeader)) return;
    
    const PacketHeader* header = reinterpret_cast<const PacketHeader*>(data);

    if (g_isHost && header->senderID != g_network->getPeerID()) {
        switch (header->type) {
            case PacketType::OBJECT_ADD:
            case PacketType::OBJECT_DELETE:
            case PacketType::OBJECT_UPDATE:
            case PacketType::MOUSE_MOVE:
            case PacketType::SELECT_CHANGE:
            case PacketType::COLOR_SYNC:
            case PacketType::PLAYER_POSITION:
                g_network->relayPacket(header->senderID, data, size);
                break;
            default:
                break;
        }
    }
    
    switch (header->type) {
        case PacketType::HANDSHAKE: {
            if (size < sizeof(HandshakePacket)) break;
            const HandshakePacket* packet = reinterpret_cast<const HandshakePacket*>(data);
            std::string theirVersion = safeStr(packet->version);
            std::string theirUsername = safeStr(packet->username);
            // i think we want to do this in another way but it works for now
            std::string myVersion = Mod::get()->getVersion().toNonVString();
            log::info("got handshake from {}, their version '{}' my version '{}'", packet->header.senderID, theirVersion, myVersion);
            
            log::info("registering peer {} as '{}'", packet->header.senderID, theirUsername);
            g_network->addPeer(packet->header.senderID, theirUsername);
            if (g_isHost){
                g_network->broadcastPeerJoined(packet->header.senderID, theirUsername);

                // we MUST do this in another way
                if (!g_network->checkPassword(safeStr(packet->password))){
                    log::info("user connecting password is incorrect");
                    kickPeer(packet->header.senderID, "Wrong Password");
                    break;
                }

                if (myVersion != theirVersion){
                    log::warn("version mismatch, kicking {}", packet->header.senderID);
                    kickPeer(packet->header.senderID, "Version Mismatch");
                    break;
                }

                g_network->sendLobbyState(packet->header.senderID);
            }
            break;
        }
        case PacketType::KICK_USER: {
            if (size < sizeof(KickPacket)) break;
            const KickPacket* packet = reinterpret_cast<const KickPacket*>(data);
            if (!g_isHost && packet->userToKick == g_network->getPeerID()){
                g_network->gotKicked(safeStr(packet->kickReason));
                break;
            }
            onPeerLeft(packet->userToKick);
            break;
        }
        case PacketType::PEER_JOINED: {
            if (size < sizeof(PeerJoinedPacket)) break;
            const PeerJoinedPacket* packet = reinterpret_cast<const PeerJoinedPacket*>(data);
            std::string theirUsername = safeStr(packet->username);
            g_network->addPeer(packet->peerID, theirUsername);
            log::info("peer joined {} ({})", packet->peerID, theirUsername);
            break;
        }
        case PacketType::PEER_LEFT: {
            if (size < sizeof(PeerLeftPacket)) break;
            const PeerLeftPacket* packet = reinterpret_cast<const PeerLeftPacket*>(data);
            onPeerLeft(packet->peerID);
            break;
        }
        case PacketType::LOBBY_SYNC: {
            if (size < sizeof(LobbySyncPacket)) break;
            const LobbySyncPacket* packet = reinterpret_cast<const LobbySyncPacket*>(data);

            g_network->m_peersInLobby.clear();

            for (uint32_t i = 0; i < packet->memberCount && i < maxPlayers; i++){
                g_network->addPeer(
                    packet->members[i].peerID,
                    packet->members[i].username
                );
            }

            log::info("lobby synced: {} members", packet->memberCount);
            break;
        }
        case PacketType::FULL_SYNC_REQUEST: {
            log::info("got full sync request from {}, am i host: {}", header->senderID, g_isHost);
            if (g_isHost) {
                sendFullState(header->senderID);
            }
            break;
        }
        case PacketType::FULL_SYNC_END: {
            m_localObjects.clear();
            trackExistingObjects();
            auto editor = getEditorLayer();
            if (editor && editor->m_editorUI) {
                editor->m_editorUI->updateButtons();
            }
            break;
        }
        case PacketType::OBJECT_ADD: {
            if (size < offsetof(ObjectStringPacket, objectString)) break;
            const ObjectStringPacket* packet = reinterpret_cast<const ObjectStringPacket*>(data);
            if (size < offsetof(ObjectStringPacket, objectString) + packet->chunkLength) break;
            std::string uid = safeStr(packet->uid);

            if (packet->chunkIndex == 0) m_incomingChunks[uid] = ChunkBuffer{};
            m_incomingChunks[uid].data.append(packet->objectString, packet->chunkLength);

            if (!packet->hasMore) {
                std::string fullString = m_incomingChunks[uid].data;
                m_incomingChunks.erase(uid);
                onRemoteObjectAdded(uid, fullString);
            }
            break;
        }
        case PacketType::OBJECT_DELETE: {
            if (size < sizeof(ObjectDeletePacket)) break;
            const ObjectDeletePacket* packet = reinterpret_cast<const ObjectDeletePacket*>(data);
            onRemoteObjectDestroyed(*packet);
            break;
        }
        case PacketType::OBJECT_UPDATE: {
            if (size < offsetof(ObjectStringPacket, objectString)) break;
            const ObjectStringPacket* packet = reinterpret_cast<const ObjectStringPacket*>(data);
            if (size < offsetof(ObjectStringPacket, objectString) + packet->chunkLength) break;
            std::string uid = safeStr(packet->uid);

            if (packet->chunkIndex == 0) m_incomingChunks[uid] = ChunkBuffer{};
            m_incomingChunks[uid].data.append(packet->objectString, packet->chunkLength);

            if (!packet->hasMore) {
                std::string fullString = m_incomingChunks[uid].data;
                m_incomingChunks.erase(uid);
                
                m_pendingObjectUpdates[uid] = fullString;
            }
            break;
        }
        case PacketType::MOUSE_MOVE: {
            if (size < sizeof(MousePacket)) break;
            const MousePacket* packet = reinterpret_cast<const MousePacket*>(data);
            onRemoteCursorUpdate(packet->header.senderID, packet->x, packet->y);
            break;
        }
        case PacketType::COLOR_SYNC: {
            onRemoteColorsChanged(*reinterpret_cast<const ColorChannelsPacket*>(data), size);
            break;
        }
        case PacketType::SELECT_CHANGE: {
            if (size < sizeof(SelectPacket)) break;
            const SelectPacket* packet = reinterpret_cast<const SelectPacket*>(data);
            
            if (packet->chunkIndex == 0) {
                m_remoteSelections[packet->header.senderID].clear();
            }
            
            for (uint32_t i = 0; i < packet->countInChunk && i < 50; i++) {
                std::string uid = safeStr(packet->uids[i]);
                m_remoteSelections[packet->header.senderID][uid] = 3.0f;
            }
            
            if (!packet->hasMore) {
                onRemoteSelectionChanged(packet->header.senderID);
            }
            
            break;
        }
        case PacketType::LEVEL_SETTINGS: {
            if (size < sizeof(LevelSettingsPacket)) break;
            const LevelSettingsPacket* packet = reinterpret_cast<const LevelSettingsPacket*>(data);
            onRemoteLevelSettingsChanged(*packet);
            break;
        }
        case PacketType::PLAYER_POSITION: {
            if (size < sizeof(PlayerPositionPacket)) break;
            const PlayerPositionPacket* packet = reinterpret_cast<const PlayerPositionPacket*>(data);
            
            auto editorLayer = getEditorLayer();
            if (editorLayer){
                onRemotePlayerPosition(*packet, editorLayer);
            }else{
                log::error("editor layer does not exist!");
            }

            break;
        }
        default:
            log::warn("Unknown packet type: {}", (int)header->type);
            break;
    }
}

void SyncManager::trackExistingObjects(){
    auto editor = getEditorLayer();
    if (!editor) return;

    auto allObjects = editor->m_objects;
    if (!allObjects) return;

    for (auto obj : CCArrayExt<GameObject*>(allObjects)) {
        if (!isTrackedObject(obj)){
            std::string uid = generateUID();
            trackObject(uid, obj);
        }
    }
}

void SyncManager::pruneStaleTrackedObjects() {
    auto editor = getEditorLayer();
    if (!editor || !editor->m_objects) return;

    std::unordered_set<GameObject*> editorObjects;
    editorObjects.reserve(editor->m_objects->count());
    for (int i = 0; i < editor->m_objects->count(); i++) {
        editorObjects.insert(static_cast<GameObject*>(editor->m_objects->objectAtIndex(i)));
    }

    std::vector<std::string> stale;
    for (auto& [uid, obj] : m_syncedObjects) {
        if (!editorObjects.count(obj)) {
            stale.push_back(uid);
        }
    }

    if (stale.empty()) return;

    for (auto& uid : stale) {
        m_localObjects.erase(m_syncedObjects[uid]);
        untrackObject(uid);

        for (auto& [userId, selection] : m_remoteSelections) {
            selection.erase(uid);
        }
    }

    for (auto& [userId, selection] : m_remoteSelections) {
        onRemoteSelectionChanged(userId);
    }
}

void SyncManager::syncAfterUndoRedo() {
    auto editor = getEditorLayer();
    if (!editor || !editor->m_objects) return;

    std::unordered_set<GameObject*> editorObjects;
    editorObjects.reserve(editor->m_objects->count());
    for (int i = 0; i < editor->m_objects->count(); i++) {
        editorObjects.insert(static_cast<GameObject*>(editor->m_objects->objectAtIndex(i)));
    }

    // removed by undo
    std::vector<std::string> removed;
    for (auto& [uid, obj] : m_syncedObjects) {
        if (!editorObjects.count(obj)) {
            ObjectDeletePacket pkt;
            pkt.header.type = PacketType::OBJECT_DELETE;
            pkt.header.timestamp = getCurrentTimestamp();
            pkt.header.senderID = g_network->getPeerID();
            strncpy(pkt.uid, uid.c_str(), 31);
            pkt.uid[31] = '\0';
            g_network->sendPacket(&pkt, sizeof(pkt));
            removed.push_back(uid);
        }
    }
    for (auto& uid : removed) {
        m_localObjects.erase(m_syncedObjects[uid]);
        untrackObject(uid);

        for (auto& [userId, selection] : m_remoteSelections) {
            selection.erase(uid);
        }
    }

    if (!removed.empty()) {
        for (auto& [userId, selection] : m_remoteSelections) {
            onRemoteSelectionChanged(userId);
        }
    }

    // restored by undo
    for (auto obj : CCArrayExt<GameObject*>(editor->m_objects)) {
        if (!isTrackedObject(obj)) {
            onLocalObjectAdded(obj);
        }
    }

    if (editor->m_editorUI) {
        auto selected = editor->m_editorUI->getSelectedObjects();
        if (selected) {
            for (auto obj : CCArrayExt<GameObject*>(selected)) {
                if (isTrackedObject(obj)) {
                    onLocalObjectModified(obj);
                }
            }
        }
    }
}

void SyncManager::clearAllRemoteState(){
    for (auto& [userId, highlights] : m_remoteSelectionHighlights) {
        for (auto sprite : highlights){
            if (sprite){
                MouseTooltip::get()->unregisterRegion(sprite->getParent());
                sprite->removeFromParent();
            }
        }
    }
    m_remoteSelectionHighlights.clear();
    m_remoteSelections.clear();

    for (auto& [userId, cursor] : m_remoteCursors) {
        if (cursor) cursor->removeFromParent();
    }
    m_remoteCursors.clear();

    m_syncedObjects.clear();
    m_localObjects.clear();
    m_incomingChunks.clear();
    m_pendingObjectUpdates.clear();

    m_lastColors.clear();
    m_pendingColors.clear();
    m_colorsSeeded = false;

    MouseTooltip::get()->clear();
}

void SyncManager::removeRemoteCursor(uint32_t userID) {
    auto it = m_remoteCursors.find(userID);
    if (it == m_remoteCursors.end()) return;

    if (it->second) it->second->removeFromParent();
    m_remoteCursors.erase(it);
}

void SyncManager::onPeerLeft(uint32_t peerID) {
    g_network->removePeer(peerID);
    m_remoteSelections[peerID].clear();
    onRemoteSelectionChanged(peerID);
    m_remoteSelections.erase(peerID);
    m_remoteSelectionHighlights.erase(peerID);
    removeRemoteCursor(peerID);
    log::info("peer left {}", peerID);
}

void SyncManager::clearPeerState(uint32_t peerID) {
    removeRemoteCursor(peerID);
    auto highlightsIt = m_remoteSelectionHighlights.find(peerID);
    if (highlightsIt != m_remoteSelectionHighlights.end()) {
        for (auto sprite : highlightsIt->second) {
            if (sprite) {
                MouseTooltip::get()->unregisterRegion(sprite->getParent());
                sprite->removeFromParent();
            }
        }
        m_remoteSelectionHighlights.erase(highlightsIt);
    }
    m_remoteSelections.erase(peerID);
    auto playerIt = m_remotePlayers.find(peerID);
    if (playerIt != m_remotePlayers.end()) {
        if (playerIt->second.player) {
            playerIt->second.player->removeFromParent();
            playerIt->second.player->destroyObject();
        }
        if (playerIt->second.player2) {
            playerIt->second.player2->removeFromParent();
            playerIt->second.player2->destroyObject();
        }
        m_remotePlayers.erase(playerIt);
    }
}
