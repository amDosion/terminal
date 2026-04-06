// Copyright (c) Microsoft Corporation.
// Licensed under the MIT license.

#pragma once

#include "MasterConnection.g.h"
#include "SlaveConnection.h"
#include "BaseTerminalConnection.h"

#include <mutex>
#include <unordered_map>
#include <regex>
#include <atomic>
#include <thread>
#include <winsock2.h>
#include <ws2tcpip.h>

namespace winrt::Microsoft::Terminal::TerminalConnection::implementation
{
    // Forward declarations
    struct NetworkSlaveSession;

    // Represents a registered slave (local or network)
    struct SlaveEntry
    {
        std::wstring slaveId;
        std::wstring displayName;
        SlaveType type{ SlaveType::Local };
        std::wstring remoteAddress;
        bool isConnected{ false };

        // For local slaves: direct connection reference
        ITerminalConnection localConnection{ nullptr };
        ITerminalConnection::TerminalOutput_revoker outputRevoker;

        // For network slaves: socket handle
        SOCKET networkSocket{ INVALID_SOCKET };
        std::thread receiveThread;
    };

    struct MasterConnection : MasterConnectionT<MasterConnection>,
                              BaseTerminalConnection<MasterConnection>
    {
    public:
        explicit MasterConnection(ITerminalConnection wrappedConnection);
        ~MasterConnection();

        // ITerminalConnection
        void Initialize(const Windows::Foundation::Collections::ValueSet& settings);
        void Start();
        void WriteInput(const winrt::array_view<const char16_t> data);
        void Resize(uint32_t rows, uint32_t columns);
        void Close();

        // Slave management
        winrt::hstring RegisterLocalSlave(ITerminalConnection const& slaveConnection,
                                          winrt::hstring const& displayName);
        void UnregisterSlave(winrt::hstring const& slaveId);
        SlaveInfo GetSlaveInfo(winrt::hstring const& slaveId);

        // Network
        void StartNetworkListener(uint16_t port);
        void StopNetworkListener();
        bool IsListening() const;

        // Command routing
        void SendToSlave(winrt::hstring const& slaveId, winrt::hstring const& command);
        void SendToMultipleSlaves(winrt::array_view<winrt::hstring const> slaveIds,
                                  winrt::hstring const& command);
        void SendToAllSlaves(winrt::hstring const& command);

        // Events
        til::typed_event<MasterConnection, SlaveOutputEventArgs> SlaveOutput;
        til::typed_event<MasterConnection, SlaveStatusEventArgs> SlaveStatusChanged;
        til::event<TerminalOutputHandler> TerminalOutput;

    private:
        // Command parsing: detects @ID, @ID1,ID2, @all patterns
        struct ParsedCommand
        {
            enum class Target
            {
                None,       // No @ prefix - normal local command
                Single,     // @ID command
                Multiple,   // @ID1,ID2 command
                All         // @all command
            };
            Target target{ Target::None };
            std::vector<std::wstring> targetIds;
            std::wstring command;
        };

        ParsedCommand _ParseCommand(std::wstring_view input) const;
        void _ExecuteCommand(const ParsedCommand& parsed);

        // Output formatting for master console
        void _PrintToMaster(const std::wstring& text);
        void _PrintSlaveOutput(const std::wstring& slaveId, const std::wstring& output);
        void _PrintStatus(const std::wstring& message);
        void _PrintError(const std::wstring& message);
        void _PrintSlaveList();

        // Slave ID generation
        std::wstring _GenerateSlaveId();

        // Network thread functions
        void _NetworkListenerThread(uint16_t port);
        void _NetworkReceiveThread(const std::wstring& slaveId);
        void _SendNetworkData(SOCKET sock, const std::wstring& data);
        std::wstring _ReceiveNetworkData(SOCKET sock);

        // Local slave output handler
        void _OnLocalSlaveOutput(const std::wstring& slaveId,
                                 const winrt::array_view<const char16_t> output);

        // Wrapped connection (master's own shell)
        ITerminalConnection _wrappedConnection{ nullptr };
        ITerminalConnection::TerminalOutput_revoker _wrappedOutputRevoker;
        ITerminalConnection::StateChanged_revoker _wrappedStateRevoker;

        // Slave registry
        std::unordered_map<std::wstring, std::unique_ptr<SlaveEntry>> _slaves;
        mutable std::mutex _slavesMutex;
        std::atomic<uint32_t> _nextSlaveId{ 1 };

        // Network listener
        std::atomic<bool> _listening{ false };
        SOCKET _listenerSocket{ INVALID_SOCKET };
        std::thread _listenerThread;

        // Input buffer for command line editing
        std::wstring _inputBuffer;
    };
}

namespace winrt::Microsoft::Terminal::TerminalConnection::factory_implementation
{
    BASIC_FACTORY(MasterConnection);
}
