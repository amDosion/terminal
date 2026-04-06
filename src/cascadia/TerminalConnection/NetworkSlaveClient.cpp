// Copyright (c) Microsoft Corporation.
// Licensed under the MIT license.

#include "pch.h"
#include "NetworkSlaveClient.h"
#include "NetworkSlaveClient.g.cpp"

#pragma comment(lib, "Ws2_32.lib")

namespace winrt::Microsoft::Terminal::TerminalConnection::implementation
{
    // Must match MasterConnection.cpp
    static constexpr uint32_t PACKET_MAGIC = 0x4D534C56;
    static constexpr uint16_t PROTOCOL_VERSION = 1;
    static constexpr size_t MAX_PACKET_SIZE = 1024 * 1024;

    enum class PacketType : uint8_t
    {
        Handshake = 0x01,
        HandshakeAck = 0x02,
        Command = 0x10,
        Output = 0x20,
        Heartbeat = 0x30,
        Disconnect = 0xFF
    };

    #pragma pack(push, 1)
    struct PacketHeader
    {
        uint32_t magic{ PACKET_MAGIC };
        uint16_t version{ PROTOCOL_VERSION };
        PacketType type{};
        uint32_t payloadLength{ 0 };
    };
    #pragma pack(pop)

    // ANSI helpers for local display
    static constexpr std::wstring_view ANSI_RESET = L"\x1b[0m";
    static constexpr std::wstring_view ANSI_GREEN = L"\x1b[32m";
    static constexpr std::wstring_view ANSI_RED = L"\x1b[31m";
    static constexpr std::wstring_view ANSI_CYAN = L"\x1b[36m";
    static constexpr std::wstring_view ANSI_DIM = L"\x1b[2m";

    NetworkSlaveClient::NetworkSlaveClient(
        winrt::hstring masterHost,
        uint16_t masterPort,
        winrt::hstring displayName) :
        _masterHost(masterHost),
        _masterPort(masterPort),
        _displayName(displayName)
    {
        WSADATA wsaData{};
        WSAStartup(MAKEWORD(2, 2), &wsaData);
    }

    NetworkSlaveClient::~NetworkSlaveClient()
    {
        Close();
        WSACleanup();
    }

    void NetworkSlaveClient::Initialize(const Windows::Foundation::Collections::ValueSet& /*settings*/)
    {
    }

    void NetworkSlaveClient::Start()
    {
        _running.store(true);
        _transitionToState(ConnectionState::Connecting);

        _connectThread = std::thread([this]() { _ConnectThread(); });
    }

    void NetworkSlaveClient::WriteInput(const winrt::array_view<const char16_t> data)
    {
        if (_socket == INVALID_SOCKET || !_running.load())
        {
            return;
        }

        // Send local input as output to master (so master can see what's happening)
        auto text = std::wstring(data.begin(), data.end());
        _SendPacket(static_cast<uint8_t>(PacketType::Output), text);
    }

    void NetworkSlaveClient::Resize(uint32_t /*rows*/, uint32_t /*columns*/)
    {
        // Could send resize info to master if needed
    }

    void NetworkSlaveClient::Close()
    {
        _running.store(false);

        if (_socket != INVALID_SOCKET)
        {
            _SendPacket(static_cast<uint8_t>(PacketType::Disconnect), L"");
            closesocket(_socket);
            _socket = INVALID_SOCKET;
        }

        if (_connectThread.joinable())
        {
            _connectThread.join();
        }
        if (_receiveThread.joinable())
        {
            _receiveThread.join();
        }

        _transitionToState(ConnectionState::Closed);
    }

    winrt::hstring NetworkSlaveClient::AssignedSlaveId() const
    {
        return winrt::hstring(_assignedSlaveId);
    }

    bool NetworkSlaveClient::IsConnectedToMaster() const
    {
        return _socket != INVALID_SOCKET && _running.load();
    }

    void NetworkSlaveClient::_ConnectThread()
    {
        _socket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (_socket == INVALID_SOCKET)
        {
            auto err = std::wstring(ANSI_RED) + L"[slave] Failed to create socket" +
                       std::wstring(ANSI_RESET) + L"\r\n";
            TerminalOutput.raise(winrt_wstring_to_array_view(err));
            _transitionToState(ConnectionState::Failed);
            return;
        }

        // Resolve master address
        sockaddr_in masterAddr{};
        masterAddr.sin_family = AF_INET;
        masterAddr.sin_port = htons(_masterPort);

        if (InetPtonW(AF_INET, _masterHost.c_str(), &masterAddr.sin_addr) != 1)
        {
            // Try resolving as hostname
            addrinfo hints{}, *result = nullptr;
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_STREAM;

            auto hostNarrow = winrt::to_string(winrt::hstring(_masterHost));
            if (getaddrinfo(hostNarrow.c_str(), nullptr, &hints, &result) != 0 || !result)
            {
                auto err = std::wstring(ANSI_RED) + L"[slave] Cannot resolve master: " +
                           _masterHost + std::wstring(ANSI_RESET) + L"\r\n";
                TerminalOutput.raise(winrt_wstring_to_array_view(err));
                _transitionToState(ConnectionState::Failed);
                return;
            }
            masterAddr.sin_addr = reinterpret_cast<sockaddr_in*>(result->ai_addr)->sin_addr;
            freeaddrinfo(result);
        }

        // Display connecting message
        auto msg = std::wstring(ANSI_CYAN) + L"[slave] Connecting to master at " +
                   _masterHost + L":" + std::to_wstring(_masterPort) + L"..." +
                   std::wstring(ANSI_RESET) + L"\r\n";
        TerminalOutput.raise(winrt_wstring_to_array_view(msg));

        if (connect(_socket, reinterpret_cast<sockaddr*>(&masterAddr), sizeof(masterAddr)) == SOCKET_ERROR)
        {
            auto err = std::wstring(ANSI_RED) + L"[slave] Connection failed" +
                       std::wstring(ANSI_RESET) + L"\r\n";
            TerminalOutput.raise(winrt_wstring_to_array_view(err));
            closesocket(_socket);
            _socket = INVALID_SOCKET;
            _transitionToState(ConnectionState::Failed);
            return;
        }

        // Send handshake with display name
        _SendPacket(static_cast<uint8_t>(PacketType::Handshake), _displayName);

        // Receive assigned slave ID
        _assignedSlaveId = _ReceivePacket();
        if (_assignedSlaveId.empty())
        {
            auto err = std::wstring(ANSI_RED) + L"[slave] Handshake failed" +
                       std::wstring(ANSI_RESET) + L"\r\n";
            TerminalOutput.raise(winrt_wstring_to_array_view(err));
            closesocket(_socket);
            _socket = INVALID_SOCKET;
            _transitionToState(ConnectionState::Failed);
            return;
        }

        _transitionToState(ConnectionState::Connected);

        auto connMsg = std::wstring(ANSI_GREEN) + L"[slave] Connected to master! Assigned ID: " +
                       _assignedSlaveId + std::wstring(ANSI_RESET) + L"\r\n";
        TerminalOutput.raise(winrt_wstring_to_array_view(connMsg));

        // Start receiving commands from master
        _receiveThread = std::thread([this]() { _ReceiveThread(); });
    }

    void NetworkSlaveClient::_ReceiveThread()
    {
        while (_running.load() && _socket != INVALID_SOCKET)
        {
            auto data = _ReceivePacket();
            if (data.empty())
            {
                if (_running.load())
                {
                    auto err = std::wstring(ANSI_RED) +
                               L"[slave] Lost connection to master" +
                               std::wstring(ANSI_RESET) + L"\r\n";
                    TerminalOutput.raise(winrt_wstring_to_array_view(err));
                }
                break;
            }

            // Display the command received from master
            auto cmdMsg = std::wstring(ANSI_DIM) + L"[master => " + _assignedSlaveId +
                          L"] " + std::wstring(ANSI_RESET) + data + L"\r\n";
            TerminalOutput.raise(winrt_wstring_to_array_view(cmdMsg));
        }

        _running.store(false);
        _transitionToState(ConnectionState::Closed);
    }

    void NetworkSlaveClient::_SendPacket(uint8_t type, const std::wstring& data)
    {
        if (_socket == INVALID_SOCKET)
        {
            return;
        }

        PacketHeader header{};
        header.type = static_cast<PacketType>(type);
        header.payloadLength = static_cast<uint32_t>(data.size() * sizeof(wchar_t));

        send(_socket, reinterpret_cast<const char*>(&header), sizeof(header), 0);
        if (header.payloadLength > 0)
        {
            send(_socket, reinterpret_cast<const char*>(data.data()), header.payloadLength, 0);
        }
    }

    std::wstring NetworkSlaveClient::_ReceivePacket()
    {
        PacketHeader header{};
        int received = recv(_socket, reinterpret_cast<char*>(&header), sizeof(header), MSG_WAITALL);
        if (received != sizeof(header) || header.magic != PACKET_MAGIC)
        {
            return {};
        }

        if (header.payloadLength == 0)
        {
            return {};
        }

        if (header.payloadLength > MAX_PACKET_SIZE)
        {
            return {};
        }

        std::vector<wchar_t> buffer(header.payloadLength / sizeof(wchar_t));
        received = recv(_socket, reinterpret_cast<char*>(buffer.data()), header.payloadLength, MSG_WAITALL);
        if (received != static_cast<int>(header.payloadLength))
        {
            return {};
        }

        return std::wstring(buffer.begin(), buffer.end());
    }
}
