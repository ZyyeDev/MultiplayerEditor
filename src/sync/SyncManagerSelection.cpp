#include <Geode/Geode.hpp>
#include <Geode/ui/Label.hpp>
#include <algorithm>
#include <climits>
#include <cstring>
#include "SyncManager.hpp"
#include "../network/NetworkManager.hpp"
#include "../network/Packets.hpp"
#include "../utils/MouseTooltip.hpp"

extern NetworkManager* g_network;

void SyncManager::onLocalCursorUpdate(CCPoint position){
    float distance = ccpDistance(m_CursorPos, position);
    if (distance < 0.5f) return;

    m_CursorPos = position;

    MousePacket packet;
    packet.header.type = PacketType::MOUSE_MOVE;
    packet.header.timestamp = getCurrentTimestamp();
    packet.header.senderID = g_network->getPeerID();

    packet.x = position.x;
    packet.y = position.y;

    g_network->sendPacket(&packet, sizeof(packet));
}

ccColor3B SyncManager::colorForUser(uint32_t userID){
    static const ccColor3B palette[] = {
        {255, 80, 80},
        {80, 160, 255},
        {255, 200, 60},
        {130, 255, 130},
        {255, 120, 255},
        {80, 255, 220},
        {255, 160, 80},
        {180, 140, 255},
    };

    return palette[userID % (sizeof(palette) / sizeof(palette[0]))];
}

void SyncManager::onRemoteCursorUpdate(const uint32_t& userID, int x, int y){
    CCPoint position = ccp(x, y);

    auto it = m_remoteCursors.find(userID);
    if (it == m_remoteCursors.end()){
        auto editor = getEditorLayer();
        if (!editor || !editor->m_objectLayer) return;

        auto cursor = CCSprite::create("cursor.png"_spr);
        if (!cursor) return;

        cursor->setZOrder(INT_MAX);
        cursor->setPosition(position);
        cursor->setColor(colorForUser(userID));

        auto peers = g_network->m_peersInLobby;
        auto nameIt = peers.find(userID);
        if (nameIt != peers.end()) {
            auto label = geode::Label::create(nameIt->second, "chatFont.fnt");
            label->setScale(0.45f);
            label->setPosition(ccp(
                cursor->getContentSize().width / 2.f,
                cursor->getContentSize().height + 6.f
            ));
            label->setZOrder(1);
            label->setColor(colorForUser(userID));
            cursor->addChild(label);
        }

        editor->m_objectLayer->addChild(cursor);
        m_remoteCursors[userID] = cursor;
    } else {
        it->second->setPosition(position);
    }
}

bool SyncManager::isObjectLockedByOther(GameObject* obj, uint32_t* outUserID){
    if (!isTrackedObject(obj)) return false;

    std::string uid = getObjectUid(obj);
    uint32_t myID = g_network->getPeerID();

    for (auto& [userId, selection] : m_remoteSelections){
        if (userId == myID) continue;

        auto it = selection.find(uid);
        if (it != selection.end() && it->second > 0.f){
            if (outUserID) *outUserID = userId;
            return true;
        }
    }

    return false;
}

void SyncManager::updateLocks(float dt){
    flushPendingObjectUpdates();

    for (auto& [userId, selection] : m_remoteSelections){
        std::vector<std::string> expired;
        for (auto& [uid, ttl] : selection){
            ttl -= dt;
            if (ttl <= 0.f) expired.push_back(uid);
        }
        bool changed = !expired.empty();
        for (auto& uid : expired) selection.erase(uid);
        if (changed) onRemoteSelectionChanged(userId);
    }
}

void SyncManager::flushPendingObjectUpdates(){
    if (m_pendingObjectUpdates.empty()) return;

    auto batch = std::move(m_pendingObjectUpdates);
    m_pendingObjectUpdates.clear();

    for (auto& [uid, objString] : batch){
        onRemoteObjectModified(uid, objString);
    }
}

void SyncManager::onLocalSelectionChanged(CCArray* selectedObjects){
    if (!selectedObjects){
        log::error("selected objects is null!!");
        return;
    }

    std::vector<std::string> uids;
    for (auto obj : CCArrayExt<GameObject*>(selectedObjects)){
        if (isTrackedObject(obj)){
            uids.push_back(getObjectUid(obj));
        }
    }

    uint32_t totalCount = uids.size();
    uint32_t chunkIndex = 0;

    // keep this at 50 cuz the packets fixed size uid array will bite us otherwise
    for (size_t i = 0; i < uids.size(); i += 50){
        SelectPacket packet;
        packet.header.type = PacketType::SELECT_CHANGE;
        packet.header.timestamp = getCurrentTimestamp();
        packet.header.senderID = g_network->getPeerID();

        packet.chunkIndex = chunkIndex++;
        packet.totalCount = totalCount;

        uint32_t countInChunk = std::min((size_t)50, uids.size() - i);
        packet.countInChunk = countInChunk;
        packet.hasMore = i + 50 < uids.size();

        for (uint32_t j = 0; j < countInChunk; j++){
            strcpy(
                packet.uids[j],
                uids[i + j].c_str()
            );
        }
        g_network->sendPacket(&packet, sizeof(packet));
    }

    if (uids.empty()){
        SelectPacket packet;
        packet.header.type = PacketType::SELECT_CHANGE;
        packet.header.timestamp = getCurrentTimestamp();
        packet.header.senderID = g_network->getPeerID();
        packet.chunkIndex = 0;
        packet.totalCount = 0;
        packet.countInChunk = 0;
        packet.hasMore = false;

        g_network->sendPacket(&packet, sizeof(packet));
    }
}

void SyncManager::onRemoteSelectionChanged(const uint32_t& userID){
    if (!m_remoteSelections.contains(userID)){
        return;
    }
    if (m_remoteSelectionHighlights.contains(userID)) {
        auto& highlights = m_remoteSelectionHighlights[userID];
        for (auto sprite : highlights){
            if (sprite){
                MouseTooltip::get()->unregisterRegion(sprite->getParent());
                sprite->removeFromParent();
            }
        }
        highlights.clear();
    }

    auto editor = getEditorLayer();
    if (!editor) return;
    if (!editor->m_objectLayer) return;

    auto& selection = m_remoteSelections[userID];
    auto peers = g_network->m_peersInLobby;
    auto nameIt = peers.find(userID);
    std::string username = nameIt != peers.end() ? nameIt->second.c_str() : "someone";

    for (const auto& [uid, ttl] : selection){
        if (ttl <= 0.f) continue;
        auto it = m_syncedObjects.find(uid);
        if (it == m_syncedObjects.end()) continue;

        GameObject* obj = it->second;

        auto highlight = CCSprite::createWithSpriteFrameName("whiteSquare60_001.png");
        if (!highlight){
            continue;
        }

        highlight->setColor(colorForUser(userID));
        highlight->setOpacity(128);

        CCSize objSize = obj->getContentSize();
        highlight->setScaleX(objSize.width / highlight->getContentSize().width);
        highlight->setScaleY(objSize.height / highlight->getContentSize().height);

        highlight->setAnchorPoint(obj->getAnchorPoint());

        CCPoint anchorPoint = obj->getAnchorPoint();
        highlight->setPosition(ccp(objSize.width * anchorPoint.x, objSize.height * anchorPoint.y));

        highlight->setZOrder(obj->getZOrder() - 1);

        obj->addChild(highlight);
        m_remoteSelectionHighlights[userID].push_back(highlight);

        MouseTooltip::get()->registerRegion(obj, username + " is editing this", colorForUser(userID));
    }
}
