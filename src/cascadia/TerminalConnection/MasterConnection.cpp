// Copyright (c) Microsoft Corporation.
// Licensed under the MIT license.
//
// MasterConnection: The central hub of the master-slave terminal architecture.
// Wraps a real terminal connection (the master's own shell) and adds:
//   - @ID command routing to specific slaves
//   - Aggregated output display from all slaves
//   - Network listener for LAN slave connections
//   - Slave lifecycle management

#include "pch.h"
#include "MasterConnection.h"
#include "MasterConnection.g.cpp"
#include "SlaveInfo.g.cpp"
#include "SlaveOutputEventArgs.g.cpp"
#include "SlaveStatusEventArgs.g.cpp"

#include <wil/resource.h>
#include <sstream>
#include <iomanip>

#pragma comment(lib, "Ws2_32.lib")

using namespace winrt::Windows::Foundation;

namespace winrt::Microsoft::Terminal::TerminalConnection::implementation
{
    // =========================================================================
    // Network protocol constants
    // =========================================================================
    static constexpr uint16_t PROTOCOL_VERSION = 1;
    static constexpr uint32_t PACKET_MAGIC = 0x4D534C56; // 'MSLV' - Master SLaVe
    static constexpr size_t MAX_PACKET_SIZE = 1024 * 1024; // 1MB max

    // Packet types for network communication
    enum class PacketType : uint8_t
    {
        Handshake = 0x01,      // Slave -> Master: initial connection
        HandshakeAck = 0x02,   // Master -> Slave: assign slave ID
        Command = 0x10,        // Master -> Slave: execute command
        Output = 0x20,         // Slave -> Master: command output
        Heartbeat = 0x30,      // Bidirectional: keepalive
        Disconnect = 0xFF      // Either: graceful disconnect
    };

    // Wire format: [MAGIC:4][VERSION:2][TYPE:1][LENGTH:4][PAYLOAD:N]
    #pragma pack(push, 1)
    struct PacketHeader
    {
        uint32_t magic{ PACKET_MAGIC };
        uint16_t version{ PROTOCOL_VERSION };
        PacketType type{};
        uint32_t payloadLength{ 0 };
    };
    #pragma pack(pop)

    // =========================================================================
    // ANSI color helpers for master console output
    // =========================================================================
    static constexpr std::wstring_view ANSI_RESET = L"\x1b[0m";
    static constexpr std::wstring_view ANSI_BOLD = L"\x1b[1m";
    static constexpr std::wstring_view ANSI_DIM = L"\x1b[2m";
    static constexpr std::wstring_view ANSI_GREEN = L"\x1b[32m";
    static constexpr std::wstring_view ANSI_YELLOW = L"\x1b[33m";
    static constexpr std::wstring_view ANSI_CYAN = L"\x1b[36m";
    static constexpr std::wstring_view ANSI_RED = L"\x1b[31m";
    static constexpr std::wstring_view ANSI_MAGENTA = L"\x1b[35m";
    static constexpr std::wstring_view ANSI_BLUE = L"\x1b[34m";

    // Color palette for slave IDs (cycles through these)
    static const std::wstring_view SLAVE_COLORS[] = {
        L"\x1b[36m",  // Cyan
        L"\x1b[33m",  // Yellow
        L"\x1b[35m",  // Magenta
        L"\x1b[32m",  // Green
        L"\x1b[34m",  // Blue
        L"\x1b[91m",  // Bright Red
        L"\x1b[96m",  // Bright Cyan
        L"\x1b[93m",  // Bright Yellow
    };
    static constexpr size_t NUM_SLAVE_COLORS = std::size(SLAVE_COLORS);

    // =========================================================================
    // Constructor / Destructor
    // =========================================================================

    MasterConnection::MasterConnection(ITerminalConnection wrappedConnection) :
        _wrappedConnection(std::move(wrappedConnection))
    {
        // Initialize Winsock for network support
        WSADATA wsaData{};
        WSAStartup(MAKEWORD(2, 2), &wsaData);
    }

    MasterConnection::~MasterConnection()
    {
        Close();
        WSACleanup();
    }

    // =========================================================================
    // ITerminalConnection implementation
    // =========================================================================

    void MasterConnection::Initialize(const Windows::Foundation::Collections::ValueSet& settings)
    {
        _wrappedConnection.Initialize(settings);
    }

    void MasterConnection::Start()
    {
        // Hook into the wrapped connection's output
        _wrappedOutputRevoker = _wrappedConnection.TerminalOutput(
            winrt::auto_revoke,
            [weak = get_weak()](const winrt::array_view<const char16_t> output) {
                if (auto self = weak.get())
                {
                    // Forward wrapped connection output directly to master terminal
                    self->TerminalOutput.raise(output);
                }
            });

        _wrappedStateRevoker = _wrappedConnection.StateChanged(
            winrt::auto_revoke,
            [weak = get_weak()](auto&& /*sender*/, auto&& /*args*/) {
                if (auto self = weak.get())
                {
                    self->StateChanged.raise(*self, nullptr);
                }
            });

        _wrappedConnection.Start();
        _transitionToState(ConnectionState::Connected);

        // Print master banner
        _PrintStatus(L"Master Terminal initialized. Use @<ID> to command slaves.");
        _PrintStatus(L"Commands: @<ID> <cmd> | @ID1,ID2 <cmd> | @all <cmd> | @list | @help");
    }

    void MasterConnection::WriteInput(const winrt::array_view<const char16_t> data)
    {
        auto input = std::wstring(data.begin(), data.end());

        // Check for Enter key (CR or LF)
        if (input.find(L'\r') != std::wstring::npos || input.find(L'\n') != std::wstring::npos)
        {
            // Complete command line - parse and potentially route
            auto fullInput = _inputBuffer + input;
            _inputBuffer.clear();

            // Trim the input
            auto trimmed = fullInput;
            while (!trimmed.empty() && (trimmed.back() == L'\r' || trimmed.back() == L'\n'))
            {
                trimmed.pop_back();
            }

            if (!trimmed.empty() && trimmed[0] == L'@')
            {
                // This is a master command - parse and route
                auto parsed = _ParseCommand(trimmed);
                _ExecuteCommand(parsed);
                return;
            }

            // Not a master command - forward to wrapped connection
            _wrappedConnection.WriteInput(data);
        }
        else
        {
            // Buffer the input for command line parsing
            _inputBuffer += input;
            // Also echo to the wrapped connection for display
            _wrappedConnection.WriteInput(data);
        }
    }

    void MasterConnection::Resize(uint32_t rows, uint32_t columns)
    {
        _wrappedConnection.Resize(rows, columns);
    }

    void MasterConnection::Close()
    {
        StopNetworkListener();

        // Unregister all slaves
        {
            std::lock_guard lock{ _slavesMutex };
            for (auto& [id, entry] : _slaves)
            {
                entry->isConnected = false;
                if (entry->outputRevoker)
                {
                    entry->outputRevoker.revoke();
                }
                if (entry->networkSocket != INVALID_SOCKET)
                {
                    closesocket(entry->networkSocket);
                    entry->networkSocket = INVALID_SOCKET;
                }
                if (entry->receiveThread.joinable())
                {
                    entry->receiveThread.detach();
                }
            }
            _slaves.clear();
        }

        _wrappedOutputRevoker.revoke();
        _wrappedStateRevoker.revoke();

        if (_wrappedConnection)
        {
            _wrappedConnection.Close();
        }

        _transitionToState(ConnectionState::Closed);
    }

    // =========================================================================
    // Slave Management
    // =========================================================================

    winrt::hstring MasterConnection::RegisterLocalSlave(
        ITerminalConnection const& slaveConnection,
        winrt::hstring const& displayName)
    {
        auto id = _GenerateSlaveId();
        auto entry = std::make_unique<SlaveEntry>();
        entry->slaveId = id;
        entry->displayName = displayName.c_str();
        entry->type = SlaveType::Local;
        entry->isConnected = true;
        entry->localConnection = slaveConnection;

        // Subscribe to slave's output
        auto weakSelf = get_weak();
        auto slaveId = id;
        entry->outputRevoker = slaveConnection.TerminalOutput(
            winrt::auto_revoke,
            [weakSelf, slaveId](const winrt::array_view<const char16_t> output) {
                if (auto self = weakSelf.get())
                {
                    self->_OnLocalSlaveOutput(slaveId, output);
                }
            });

        {
            std::lock_guard lock{ _slavesMutex };
            _slaves[id] = std::move(entry);
        }

        // Notify master console
        _PrintStatus(L"Slave [" + id + L"] '" + std::wstring(displayName) + L"' registered (local)");

        // Raise status event
        auto statusArgs = winrt::make<SlaveStatusEventArgs>(
            winrt::hstring(id), true, displayName, SlaveType::Local);
        SlaveStatusChanged.raise(*this, statusArgs);

        return winrt::hstring(id);
    }

    void MasterConnection::UnregisterSlave(winrt::hstring const& slaveId)
    {
        std::wstring id{ slaveId };
        std::unique_ptr<SlaveEntry> removedEntry;

        {
            std::lock_guard lock{ _slavesMutex };
            auto it = _slaves.find(id);
            if (it == _slaves.end())
            {
                _PrintError(L"Slave [" + id + L"] not found");
                return;
            }
            removedEntry = std::move(it->second);
            _slaves.erase(it);
        }

        // Cleanup
        if (removedEntry->outputRevoker)
        {
            removedEntry->outputRevoker.revoke();
        }
        if (removedEntry->networkSocket != INVALID_SOCKET)
        {
            closesocket(removedEntry->networkSocket);
        }

        _PrintStatus(L"Slave [" + id + L"] '" + removedEntry->displayName + L"' unregistered");

        auto statusArgs = winrt::make<SlaveStatusEventArgs>(
            slaveId, false, winrt::hstring(removedEntry->displayName), removedEntry->type);
        SlaveStatusChanged.raise(*this, statusArgs);
    }

    SlaveInfo MasterConnection::GetSlaveInfo(winrt::hstring const& slaveId)
    {
        std::lock_guard lock{ _slavesMutex };
        auto it = _slaves.find(std::wstring(slaveId));
        if (it != _slaves.end())
        {
            return winrt::make<SlaveInfo>(
                winrt::hstring(it->second->slaveId),
                winrt::hstring(it->second->displayName),
                it->second->type,
                winrt::hstring(it->second->remoteAddress),
                it->second->isConnected);
        }
        return nullptr;
    }

    // =========================================================================
    // Command Parsing - @ID routing
    // =========================================================================

    MasterConnection::ParsedCommand MasterConnection::_ParseCommand(std::wstring_view input) const
    {
        ParsedCommand result;

        if (input.empty() || input[0] != L'@')
        {
            result.target = ParsedCommand::Target::None;
            result.command = input;
            return result;
        }

        // Skip the '@'
        auto rest = input.substr(1);

        // Find the first space to separate target from command
        auto spacePos = rest.find(L' ');

        std::wstring targetStr;
        if (spacePos != std::wstring_view::npos)
        {
            targetStr = rest.substr(0, spacePos);
            result.command = rest.substr(spacePos + 1);
        }
        else
        {
            targetStr = rest;
            result.command = L"";
        }

        // Parse the target
        if (targetStr == L"all" || targetStr == L"ALL" || targetStr == L"*")
        {
            result.target = ParsedCommand::Target::All;
        }
        else if (targetStr == L"list" || targetStr == L"ls")
        {
            // Special: list command
            result.target = ParsedCommand::Target::None;
            result.command = L"@list";
        }
        else if (targetStr == L"help" || targetStr == L"?")
        {
            result.target = ParsedCommand::Target::None;
            result.command = L"@help";
        }
        else if (targetStr.find(L',') != std::wstring::npos)
        {
            // Multiple targets: @ID1,ID2,ID3
            result.target = ParsedCommand::Target::Multiple;
            std::wstringstream ss(std::wstring(targetStr));
            std::wstring token;
            while (std::getline(ss, token, L','))
            {
                if (!token.empty())
                {
                    result.targetIds.push_back(token);
                }
            }
        }
        else
        {
            // Single target: @ID
            result.target = ParsedCommand::Target::Single;
            result.targetIds.push_back(std::wstring(targetStr));
        }

        return result;
    }

    void MasterConnection::_ExecuteCommand(const ParsedCommand& parsed)
    {
        // Handle special master commands first
        if (parsed.command == L"@list")
        {
            _PrintSlaveList();
            return;
        }
        if (parsed.command == L"@help")
        {
            _PrintToMaster(L"\r\n");
            _PrintToMaster(std::wstring(ANSI_BOLD) + std::wstring(ANSI_CYAN) +
                           L"=== Master Terminal Command Reference ===" +
                           std::wstring(ANSI_RESET) + L"\r\n");
            _PrintToMaster(L"  @<ID> <command>        Send command to slave <ID>\r\n");
            _PrintToMaster(L"  @<ID1>,<ID2> <command>  Send command to multiple slaves\r\n");
            _PrintToMaster(L"  @all <command>          Send command to ALL slaves\r\n");
            _PrintToMaster(L"  @* <command>            Alias for @all\r\n");
            _PrintToMaster(L"  @list / @ls             List all registered slaves\r\n");
            _PrintToMaster(L"  @help / @?              Show this help\r\n");
            _PrintToMaster(L"\r\n");
            _PrintToMaster(std::wstring(ANSI_DIM) +
                           L"  Slave output appears with colored [ID] prefix in this terminal." +
                           std::wstring(ANSI_RESET) + L"\r\n\r\n");
            return;
        }

        if (parsed.command.empty())
        {
            _PrintError(L"No command specified. Usage: @<ID> <command>");
            return;
        }

        switch (parsed.target)
        {
        case ParsedCommand::Target::Single:
        {
            if (parsed.targetIds.empty())
            {
                _PrintError(L"No target ID specified");
                return;
            }
            SendToSlave(winrt::hstring(parsed.targetIds[0]), winrt::hstring(parsed.command));
            break;
        }
        case ParsedCommand::Target::Multiple:
        {
            std::vector<winrt::hstring> ids;
            for (const auto& id : parsed.targetIds)
            {
                ids.push_back(winrt::hstring(id));
            }
            SendToMultipleSlaves(ids, winrt::hstring(parsed.command));
            break;
        }
        case ParsedCommand::Target::All:
        {
            SendToAllSlaves(winrt::hstring(parsed.command));
            break;
        }
        default:
        {
            // Should not reach here for @ commands
            _PrintError(L"Invalid command target");
            break;
        }
        }
    }

    // =========================================================================
    // Command Sending
    // =========================================================================

    void MasterConnection::SendToSlave(winrt::hstring const& slaveId, winrt::hstring const& command)
    {
        std::wstring id{ slaveId };
        std::wstring cmd{ command };

        std::lock_guard lock{ _slavesMutex };
        auto it = _slaves.find(id);
        if (it == _slaves.end())
        {
            _PrintError(L"Slave [" + id + L"] not found. Use @list to see available slaves.");
            return;
        }

        auto& entry = it->second;
        if (!entry->isConnected)
        {
            _PrintError(L"Slave [" + id + L"] is disconnected");
            return;
        }

        // Append newline to execute the command
        auto cmdWithNewline = cmd + L"\r\n";

        if (entry->type == SlaveType::Local && entry->localConnection)
        {
            // Send directly to local slave's connection
            entry->localConnection.WriteInput(winrt_wstring_to_array_view(cmdWithNewline));
            _PrintStatus(L"=> [" + id + L"] " + cmd);
        }
        else if (entry->type == SlaveType::Network && entry->networkSocket != INVALID_SOCKET)
        {
            // Send via network
            _SendNetworkData(entry->networkSocket, cmd);
            _PrintStatus(L"=> [" + id + L"] (network) " + cmd);
        }
    }

    void MasterConnection::SendToMultipleSlaves(
        winrt::array_view<winrt::hstring const> slaveIds,
        winrt::hstring const& command)
    {
        for (const auto& id : slaveIds)
        {
            SendToSlave(id, command);
        }
    }

    void MasterConnection::SendToAllSlaves(winrt::hstring const& command)
    {
        std::vector<std::wstring> ids;
        {
            std::lock_guard lock{ _slavesMutex };
            for (const auto& [id, entry] : _slaves)
            {
                if (entry->isConnected)
                {
                    ids.push_back(id);
                }
            }
        }

        if (ids.empty())
        {
            _PrintError(L"No slaves connected. Use split pane or network listener to add slaves.");
            return;
        }

        _PrintStatus(L"Broadcasting to " + std::to_wstring(ids.size()) + L" slave(s): " +
                     std::wstring(command));

        for (const auto& id : ids)
        {
            SendToSlave(winrt::hstring(id), command);
        }
    }

    // =========================================================================
    // Network Listener
    // =========================================================================

    void MasterConnection::StartNetworkListener(uint16_t port)
    {
        if (_listening.load())
        {
            _PrintError(L"Network listener already active");
            return;
        }

        _listenerThread = std::thread([this, port]() {
            _NetworkListenerThread(port);
        });

        _PrintStatus(L"Network listener starting on port " + std::to_wstring(port) + L"...");
    }

    void MasterConnection::StopNetworkListener()
    {
        _listening.store(false);

        if (_listenerSocket != INVALID_SOCKET)
        {
            closesocket(_listenerSocket);
            _listenerSocket = INVALID_SOCKET;
        }

        if (_listenerThread.joinable())
        {
            _listenerThread.join();
        }
    }

    bool MasterConnection::IsListening() const
    {
        return _listening.load();
    }

    void MasterConnection::_NetworkListenerThread(uint16_t port)
    {
        _listenerSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (_listenerSocket == INVALID_SOCKET)
        {
            _PrintError(L"Failed to create listener socket");
            return;
        }

        // Allow address reuse
        int opt = 1;
        setsockopt(_listenerSocket, SOL_SOCKET, SO_REUSEADDR,
                   reinterpret_cast<const char*>(&opt), sizeof(opt));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = INADDR_ANY;
        addr.sin_port = htons(port);

        if (bind(_listenerSocket, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR)
        {
            _PrintError(L"Failed to bind on port " + std::to_wstring(port));
            closesocket(_listenerSocket);
            _listenerSocket = INVALID_SOCKET;
            return;
        }

        if (listen(_listenerSocket, SOMAXCONN) == SOCKET_ERROR)
        {
            _PrintError(L"Failed to listen on port " + std::to_wstring(port));
            closesocket(_listenerSocket);
            _listenerSocket = INVALID_SOCKET;
            return;
        }

        _listening.store(true);
        _PrintStatus(L"Network listener active on port " + std::to_wstring(port));

        while (_listening.load())
        {
            sockaddr_in clientAddr{};
            int clientLen = sizeof(clientAddr);
            SOCKET clientSocket = accept(_listenerSocket,
                                         reinterpret_cast<sockaddr*>(&clientAddr),
                                         &clientLen);

            if (clientSocket == INVALID_SOCKET)
            {
                if (_listening.load())
                {
                    _PrintError(L"Accept failed");
                }
                continue;
            }

            // Read handshake from the client
            auto handshakeData = _ReceiveNetworkData(clientSocket);
            if (handshakeData.empty())
            {
                closesocket(clientSocket);
                continue;
            }

            // Get client IP address
            wchar_t ipStr[INET_ADDRSTRLEN]{};
            InetNtopW(AF_INET, &clientAddr.sin_addr, ipStr, INET_ADDRSTRLEN);
            auto remoteAddr = std::wstring(ipStr) + L":" +
                              std::to_wstring(ntohs(clientAddr.sin_port));

            // Register as a network slave
            auto slaveId = _GenerateSlaveId();
            auto displayName = handshakeData.empty() ? L"Remote-" + remoteAddr : handshakeData;

            auto entry = std::make_unique<SlaveEntry>();
            entry->slaveId = slaveId;
            entry->displayName = displayName;
            entry->type = SlaveType::Network;
            entry->remoteAddress = remoteAddr;
            entry->isConnected = true;
            entry->networkSocket = clientSocket;

            // Send back the assigned slave ID
            _SendNetworkData(clientSocket, slaveId);

            // Start receive thread for this slave
            entry->receiveThread = std::thread([this, slaveId]() {
                _NetworkReceiveThread(slaveId);
            });

            {
                std::lock_guard lock{ _slavesMutex };
                _slaves[slaveId] = std::move(entry);
            }

            _PrintStatus(L"Network slave [" + slaveId + L"] '" + displayName +
                         L"' connected from " + remoteAddr);

            auto statusArgs = winrt::make<SlaveStatusEventArgs>(
                winrt::hstring(slaveId), true,
                winrt::hstring(displayName), SlaveType::Network);
            SlaveStatusChanged.raise(*this, statusArgs);
        }
    }

    void MasterConnection::_NetworkReceiveThread(const std::wstring& slaveId)
    {
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard lock{ _slavesMutex };
            auto it = _slaves.find(slaveId);
            if (it != _slaves.end())
            {
                sock = it->second->networkSocket;
            }
        }

        if (sock == INVALID_SOCKET)
        {
            return;
        }

        while (true)
        {
            auto data = _ReceiveNetworkData(sock);
            if (data.empty())
            {
                // Connection lost
                break;
            }

            // Display on master console
            _PrintSlaveOutput(slaveId, data);

            // Raise event
            auto outputArgs = winrt::make<SlaveOutputEventArgs>(
                winrt::hstring(slaveId), winrt::hstring(data));
            SlaveOutput.raise(*this, outputArgs);
        }

        // Mark slave as disconnected
        {
            std::lock_guard lock{ _slavesMutex };
            auto it = _slaves.find(slaveId);
            if (it != _slaves.end())
            {
                it->second->isConnected = false;
            }
        }

        _PrintStatus(L"Network slave [" + slaveId + L"] disconnected");
    }

    void MasterConnection::_SendNetworkData(SOCKET sock, const std::wstring& data)
    {
        PacketHeader header{};
        header.type = PacketType::Command;
        header.payloadLength = static_cast<uint32_t>(data.size() * sizeof(wchar_t));

        // Send header
        send(sock, reinterpret_cast<const char*>(&header), sizeof(header), 0);
        // Send payload
        send(sock, reinterpret_cast<const char*>(data.data()), header.payloadLength, 0);
    }

    std::wstring MasterConnection::_ReceiveNetworkData(SOCKET sock)
    {
        PacketHeader header{};
        int received = recv(sock, reinterpret_cast<char*>(&header), sizeof(header), MSG_WAITALL);
        if (received != sizeof(header) || header.magic != PACKET_MAGIC)
        {
            return {};
        }

        if (header.payloadLength == 0 || header.payloadLength > MAX_PACKET_SIZE)
        {
            return {};
        }

        std::vector<wchar_t> buffer(header.payloadLength / sizeof(wchar_t));
        received = recv(sock, reinterpret_cast<char*>(buffer.data()), header.payloadLength, MSG_WAITALL);
        if (received != static_cast<int>(header.payloadLength))
        {
            return {};
        }

        return std::wstring(buffer.begin(), buffer.end());
    }

    // =========================================================================
    // Local Slave Output Handler
    // =========================================================================

    void MasterConnection::_OnLocalSlaveOutput(
        const std::wstring& slaveId,
        const winrt::array_view<const char16_t> output)
    {
        auto outputStr = std::wstring(output.begin(), output.end());
        _PrintSlaveOutput(slaveId, outputStr);

        auto outputArgs = winrt::make<SlaveOutputEventArgs>(
            winrt::hstring(slaveId), winrt::hstring(outputStr));
        SlaveOutput.raise(*this, outputArgs);
    }

    // =========================================================================
    // Master Console Output Formatting
    // =========================================================================

    void MasterConnection::_PrintToMaster(const std::wstring& text)
    {
        TerminalOutput.raise(winrt_wstring_to_array_view(text));
    }

    void MasterConnection::_PrintSlaveOutput(const std::wstring& slaveId, const std::wstring& output)
    {
        // Pick a color based on slave ID hash
        size_t colorIndex = std::hash<std::wstring>{}(slaveId) % NUM_SLAVE_COLORS;
        auto& color = SLAVE_COLORS[colorIndex];

        // Format: [ID] output line
        // Split output by lines and prefix each
        std::wstringstream ss(output);
        std::wstring line;
        while (std::getline(ss, line))
        {
            auto formatted = std::wstring(color) + L"[" + slaveId + L"]" +
                             std::wstring(ANSI_RESET) + L" " + line + L"\r\n";
            _PrintToMaster(formatted);
        }
    }

    void MasterConnection::_PrintStatus(const std::wstring& message)
    {
        auto formatted = std::wstring(ANSI_DIM) + L"[master] " +
                         std::wstring(ANSI_RESET) + std::wstring(ANSI_GREEN) +
                         message + std::wstring(ANSI_RESET) + L"\r\n";
        _PrintToMaster(formatted);
    }

    void MasterConnection::_PrintError(const std::wstring& message)
    {
        auto formatted = std::wstring(ANSI_RED) + std::wstring(ANSI_BOLD) +
                         L"[master error] " + std::wstring(ANSI_RESET) +
                         std::wstring(ANSI_RED) + message +
                         std::wstring(ANSI_RESET) + L"\r\n";
        _PrintToMaster(formatted);
    }

    void MasterConnection::_PrintSlaveList()
    {
        std::lock_guard lock{ _slavesMutex };

        _PrintToMaster(L"\r\n");
        _PrintToMaster(std::wstring(ANSI_BOLD) + std::wstring(ANSI_CYAN) +
                       L"=== Registered Slaves (" + std::to_wstring(_slaves.size()) +
                       L") ===" + std::wstring(ANSI_RESET) + L"\r\n");

        if (_slaves.empty())
        {
            _PrintToMaster(std::wstring(ANSI_DIM) +
                           L"  (no slaves registered)" +
                           std::wstring(ANSI_RESET) + L"\r\n\r\n");
            return;
        }

        for (const auto& [id, entry] : _slaves)
        {
            size_t colorIndex = std::hash<std::wstring>{}(id) % NUM_SLAVE_COLORS;
            auto& color = SLAVE_COLORS[colorIndex];

            auto status = entry->isConnected
                              ? std::wstring(ANSI_GREEN) + L"connected" + std::wstring(ANSI_RESET)
                              : std::wstring(ANSI_RED) + L"disconnected" + std::wstring(ANSI_RESET);

            auto typeStr = entry->type == SlaveType::Local ? L"local" : L"network";

            auto line = L"  " + std::wstring(color) + L"[" + id + L"]" +
                        std::wstring(ANSI_RESET) + L" " +
                        entry->displayName + L"  (" + typeStr + L", " + status + L")";

            if (!entry->remoteAddress.empty())
            {
                line += L"  " + std::wstring(ANSI_DIM) + entry->remoteAddress +
                        std::wstring(ANSI_RESET);
            }

            _PrintToMaster(line + L"\r\n");
        }
        _PrintToMaster(L"\r\n");
    }

    // =========================================================================
    // Slave ID Generation
    // =========================================================================

    std::wstring MasterConnection::_GenerateSlaveId()
    {
        auto num = _nextSlaveId.fetch_add(1);
        return L"S" + std::to_wstring(num);
    }
}
