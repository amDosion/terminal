// Copyright (c) Microsoft Corporation.
// Licensed under the MIT license.
//
// MasterSlaveManager: Integration layer between the Master-Slave connection
// system and the Pane/Tab UI system.
//
// Architecture:
//   ┌─────────────────────────────────────────────────────┐
//   │ Tab                                                 │
//   │ ┌─────────────────┬───────────────────────────────┐ │
//   │ │ MASTER Pane     │ SLAVE Pane [S1]               │ │
//   │ │ MasterConnection│ SlaveConnection               │ │
//   │ │ ┌─────────────┐ │ ┌───────────────────────────┐ │ │
//   │ │ │ Own shell   │ │ │ Wrapped ConptyConnection  │ │ │
//   │ │ │ (powershell)│ │ │ (bash, cmd, etc.)         │ │ │
//   │ │ └─────────────┘ │ └───────────────────────────┘ │ │
//   │ │                 ├───────────────────────────────┤ │
//   │ │  @S1 dir       │ SLAVE Pane [S2]               │ │
//   │ │  @all ipconfig │ SlaveConnection               │ │
//   │ │  @S1,S2 cls    │ ┌───────────────────────────┐ │ │
//   │ │  @list         │ │ Wrapped ConptyConnection  │ │ │
//   │ │                 │ └───────────────────────────┘ │ │
//   │ └─────────────────┴───────────────────────────────┘ │
//   │                                                     │
//   │ LAN Slaves (via TCP):                               │
//   │   [S3] 192.168.1.10 "DevBox"                       │
//   │   [S4] 192.168.1.20 "TestServer"                   │
//   └─────────────────────────────────────────────────────┘

#pragma once

#include <winrt/Microsoft.Terminal.TerminalConnection.h>
#include <memory>
#include <unordered_map>
#include <functional>
#include <mutex>

// Forward declarations
class Pane;

namespace winrt::TerminalApp::implementation
{
    class MasterSlaveManager
    {
    public:
        static MasterSlaveManager& Instance();

        // Initialize the master pane. Call this when the first pane is created
        // or when user activates master mode.
        void SetMasterPane(
            std::shared_ptr<Pane> masterPane,
            Microsoft::Terminal::TerminalConnection::ITerminalConnection masterConnection);

        // Register a split pane as a slave. Called when a new pane is split
        // from the master tab.
        winrt::hstring RegisterSlavePane(
            std::shared_ptr<Pane> slavePane,
            Microsoft::Terminal::TerminalConnection::ITerminalConnection slaveConnection,
            winrt::hstring displayName);

        // Unregister a slave when its pane is closed
        void UnregisterSlavePane(const winrt::hstring& slaveId);

        // Start/stop network listener for LAN slaves
        void StartNetworkListener(uint16_t port);
        void StopNetworkListener();

        // Get the MasterConnection for direct access
        Microsoft::Terminal::TerminalConnection::MasterConnection GetMasterConnection() const;

        // Check if master mode is active
        bool IsMasterMode() const;

        // Deactivate master mode
        void Deactivate();

    private:
        MasterSlaveManager() = default;

        Microsoft::Terminal::TerminalConnection::MasterConnection _masterConnection{ nullptr };
        std::weak_ptr<Pane> _masterPane;
        std::unordered_map<std::wstring, std::weak_ptr<Pane>> _slavePanes;
        mutable std::mutex _mutex;
        bool _active{ false };
    };
}
