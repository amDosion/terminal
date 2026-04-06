// Copyright (c) Microsoft Corporation.
// Licensed under the MIT license.
//
// NetworkSlaveClient: Connects a remote terminal to a master terminal over TCP.
// Used on the slave machine to establish a LAN connection to the master.

#pragma once

#include "NetworkSlaveClient.g.h"
#include "BaseTerminalConnection.h"

#include <atomic>
#include <thread>
#include <winsock2.h>
#include <ws2tcpip.h>

namespace winrt::Microsoft::Terminal::TerminalConnection::implementation
{
    struct NetworkSlaveClient : NetworkSlaveClientT<NetworkSlaveClient>,
                                BaseTerminalConnection<NetworkSlaveClient>
    {
    public:
        NetworkSlaveClient(winrt::hstring masterHost, uint16_t masterPort, winrt::hstring displayName);
        ~NetworkSlaveClient();

        // ITerminalConnection
        void Initialize(const Windows::Foundation::Collections::ValueSet& settings);
        void Start();
        void WriteInput(const winrt::array_view<const char16_t> data);
        void Resize(uint32_t rows, uint32_t columns);
        void Close();

        winrt::hstring AssignedSlaveId() const;
        bool IsConnectedToMaster() const;

        til::event<TerminalOutputHandler> TerminalOutput;

    private:
        void _ConnectThread();
        void _ReceiveThread();
        void _SendPacket(uint8_t type, const std::wstring& data);
        std::wstring _ReceivePacket();

        std::wstring _masterHost;
        uint16_t _masterPort{ 0 };
        std::wstring _displayName;
        std::wstring _assignedSlaveId;

        SOCKET _socket{ INVALID_SOCKET };
        std::atomic<bool> _running{ false };
        std::thread _connectThread;
        std::thread _receiveThread;
    };
}

namespace winrt::Microsoft::Terminal::TerminalConnection::factory_implementation
{
    BASIC_FACTORY(NetworkSlaveClient);
}
