/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message QUEUE                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/
#include "Packet.h"

using namespace xmq;

Packet Packet::clone() const
{
    Packet packet;
    packet.m_data = m_data;
    packet.m_headerSize = m_headerSize;
    packet.m_header = m_header;
    packet.m_inlineData = m_inlineData;
    packet.m_inlineSize = m_inlineSize;
    packet.m_offset = m_offset;
    return packet;
}

void Packet::bytes(const size_t size)
{
    if (m_inlineSize)
    {
        std::vector<uint8_t> resized(size);
        std::copy_n(m_inlineData.begin(), std::min<size_t>(m_inlineSize, size), resized.begin());
        m_data = std::move(resized);
        m_inlineSize = 0;
        return;
    }
    m_data.resize(size);
}

std::vector<uint8_t> Packet::takeData() &&
{
    if (m_inlineSize)
    {
        std::vector<uint8_t> body(m_inlineData.begin(), m_inlineData.begin() + m_inlineSize);
        m_inlineSize = 0;
        return body;
    }
    return std::move(m_data);
}

uint32_t Packet::readVariableLength(unsigned multiplier)
{
    uint8_t  digit;
    uint32_t value = 0;

    constexpr auto valueContinuation = 128;

    do
    {
        constexpr uint8_t valueMaskInByte = 127;
        digit = readByte();
        value += (digit & valueMaskInByte) * multiplier;
        multiplier *= valueContinuation;
    } while ((digit & valueContinuation) != 0);

    return value;
}
