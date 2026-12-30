//
//  SuperTuxKart - a fun racing game with go-kart
//  Copyright (C) 2025 kimden
//
//  This program is free software; you can redistribute it and/or
//  modify it under the terms of the GNU General Public License
//  as published by the Free Software Foundation; either version 3
//  of the License, or (at your option) any later version.
//
//  This program is distributed in the hope that it will be useful,
//  but WITHOUT ANY WARRANTY; without even the implied warranty of
//  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
//  GNU General Public License for more details.
//
//  You should have received a copy of the GNU General Public License
//  along with this program; if not, write to the Free Software
//  Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.

#include "network/requests.hpp"
#include "io/xml_node.hpp"
#include "network/server_config.hpp"
#include "network/stk_ipv6.hpp"
#include "network/protocols/server_lobby.hpp"
#include "network/socket_address.hpp"
#include "network/protocols/connect_to_peer.hpp"
#include "network/protocol_manager.hpp"

#include <vector>

void RegisterServerRequest::afterOperation()
{
    Online::XMLRequest::afterOperation();
    const XMLNode* result = getXMLData();
    std::string rec_success;
    auto sl = m_server_lobby.lock();
    if (!sl)
        return;

    // Whether CREATE succeeded, timed out, or found an existing server,
    // a fresh POLL must establish whether another CREATE is necessary.
    sl->setOnlineServerMissing(false);
    m_success = false;
    if (!hadDownloadError() && result &&
        result->get("success", &rec_success) && rec_success == "yes")
    {
        const XMLNode* server = result->getNode("server");
        const XMLNode* server_info = server ? server->getNode("server-info") : nullptr;
        unsigned server_id_online = 0;
        bool is_official = false;
        if (server_info && server_info->get("id", &server_id_online) &&
            server_id_online != 0 &&
            (!ServerConfig::m_ranked || server_info->get("official", &is_official)))
        {
            if (!is_official && ServerConfig::m_ranked)
            {
                Log::fatal("RegisterServerRequest",
                    "You don't have permission to host a ranked server.");
            }
            Log::info("RegisterServerRequest", "Server %d is now online.", server_id_online);
            sl->setServerOnlineId(server_id_online);
            sl->resetSuccessPollTime();
            m_success = true;
            return;
        }
        Log::error("RegisterServerRequest", "Incomplete server registration response.");
    }
    else
    {
        Log::error("RegisterServerRequest", "%s",
            StringUtils::wideToUtf8(getInfo()).c_str());
    }

    // Exit now if failed to register to stk addons for first time
    if (m_first_time)
        sl->doErrorLeave();
}   // RegisterServerRequest::afterOperation
// ========================================================================

void UnregisterServerRequest::afterOperation()
{
    Online::XMLRequest::afterOperation();
    const XMLNode* result = getXMLData();
    std::string rec_success;

    m_success = false;
    if (!hadDownloadError() && result &&
        result->get("success", &rec_success) && rec_success == "yes")
    {
        // Clear the server online for next register
        // For grand prix server
        if (auto sl = m_server_lobby.lock())
            sl->setServerOnlineId(0);
        m_success = true;
        return;
    }
    Log::error("UnregisterServerRequest", "%s",
        StringUtils::wideToUtf8(getInfo()).c_str());
}   // UnregisterServerRequest::afterOperation
// ========================================================================

void PollServerRequest::afterOperation()
{
    Online::XMLRequest::afterOperation();
    const XMLNode* result = getXMLData();
    std::string success;

    auto sl = m_server_lobby.lock();
    m_success = false;
    if (hadDownloadError() || !result ||
        !result->get("success", &success) || success != "yes")
    {
        const std::string info = StringUtils::wideToUtf8(getInfo());
        // A transport error alone says nothing about the registration.
        if (sl)
            sl->setOnlineServerMissing(!hadDownloadError() && result &&
                !success.empty() && info == "Server id is not found.");
        Log::error("PollServerRequest", "Poll server request failed: %s",
            info.c_str());
        return;
    }

    if (!sl)
        return;
    sl->setOnlineServerMissing(false);

    const XMLNode* users_xml = result->getNode("users");
    if (!users_xml)
    {
        Log::error("PollServerRequest", "Incomplete poll response: missing users.");
        return;
    }

    std::map<uint32_t, KeyData> keys;
    if (!sl->isWaitingForStartGame() && sl->isLegacyGPMode())
    {
        sl->resetSuccessPollTime();
        sl->replaceKeys(keys);
        m_success = true;
        return;
    }

    // Validate the entire reply before updating keys or initiating connections.
    std::vector<SocketAddress> peer_addresses;
    const bool firewalled = ServerConfig::m_firewalled_server;
    for (unsigned int i = 0; i < users_xml->getNumNodes(); i++)
    {
        uint32_t addr = 0, id = 0;
        uint16_t port = 0;
        std::string ipv6;
        const XMLNode* node = users_xml->getNode(i);
        if (!node || !node->get("id", &id) || id == 0)
        {
            Log::error("PollServerRequest", "Incomplete poll response: invalid user id.");
            return;
        }
        KeyData& key = keys[id];
        if (!node->get("aes-key", &key.m_aes_key) || key.m_aes_key.empty() ||
            !node->get("aes-iv", &key.m_aes_iv) || key.m_aes_iv.empty())
        {
            Log::error("PollServerRequest", "Incomplete poll response: missing connection keys.");
            return;
        }
        node->get("username", &key.m_name);
        node->get("country-code", &key.m_country_code);
        key.m_tried = false;
        if (firewalled)
        {
            node->get("ip", &addr);
            node->get("ipv6", &ipv6);
            if (!node->get("port", &port) || port == 0 ||
                (addr == 0 && ipv6.empty()))
            {
                Log::error("PollServerRequest", "Incomplete poll response: invalid peer address.");
                return;
            }
            SocketAddress peer_addr(addr, port);
            if (!ipv6.empty())
                peer_addr.init(ipv6, port);
            peer_addr.convertForIPv6Socket(isIPv6Socket());
            peer_addresses.push_back(peer_addr);
        }
    }

    sl->resetSuccessPollTime();
    sl->removeExpiredPeerConnection();
    for (const SocketAddress& peer_addr : peer_addresses)
    {
        std::string peer_addr_str = peer_addr.toString();
        if (sl->hasPendingPeerConnection(peer_addr_str))
            continue;

        auto ctp = std::make_shared<ConnectToPeer>(peer_addr);
        if (auto pm = m_protocol_manager.lock())
            pm->requestStart(ctp);
        sl->addPeerConnection(peer_addr_str);
    }
    m_success = true;
    sl->replaceKeys(keys);
}   // PollServerRequest::afterOperation
// ========================================================================