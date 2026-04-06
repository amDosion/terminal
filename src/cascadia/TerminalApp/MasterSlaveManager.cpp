// Copyright (c) Microsoft Corporation.
// Licensed under the MIT license.

#include "pch.h"
#include "MasterSlaveManager.h"
#include "Pane.h"

using namespace winrt::Microsoft::Terminal::TerminalConnection;

namespace winrt::TerminalApp::implementation
{
    MasterSlaveManager& MasterSlaveManager::Instance()
    {
        static MasterSlaveManager instance;
        return instance;
    }

    void MasterSlaveManager::SetMasterPane(
        std::shared_ptr<Pane> masterPane,
        ITerminalConnection masterConnection)
    {
        std::lock_guard lock{ _mutex };

        // Create a MasterConnection wrapping the original connection
        _masterConnection = winrt::make<winrt::Microsoft::Terminal::TerminalConnection::implementation::MasterConnection>(
            masterConnection);

        _masterPane = masterPane;
        _active = true;
    }

    winrt::hstring MasterSlaveManager::RegisterSlavePane(
        std::shared_ptr<Pane> slavePane,
        ITerminalConnection slaveConnection,
        winrt::hstring displayName)
    {
        std::lock_guard lock{ _mutex };

        if (!_active || !_masterConnection)
        {
            return L"";
        }

        // Register the slave connection with the master
        auto slaveId = _masterConnection.RegisterLocalSlave(slaveConnection, displayName);

        // Track the pane association
        _slavePanes[std::wstring(slaveId)] = slavePane;

        return slaveId;
    }

    void MasterSlaveManager::UnregisterSlavePane(const winrt::hstring& slaveId)
    {
        std::lock_guard lock{ _mutex };

        if (_masterConnection)
        {
            _masterConnection.UnregisterSlave(slaveId);
        }

        _slavePanes.erase(std::wstring(slaveId));
    }

    void MasterSlaveManager::StartNetworkListener(uint16_t port)
    {
        std::lock_guard lock{ _mutex };
        if (_masterConnection)
        {
            _masterConnection.StartNetworkListener(port);
        }
    }

    void MasterSlaveManager::StopNetworkListener()
    {
        std::lock_guard lock{ _mutex };
        if (_masterConnection)
        {
            _masterConnection.StopNetworkListener();
        }
    }

    winrt::Microsoft::Terminal::TerminalConnection::MasterConnection
    MasterSlaveManager::GetMasterConnection() const
    {
        std::lock_guard lock{ _mutex };
        return _masterConnection;
    }

    bool MasterSlaveManager::IsMasterMode() const
    {
        std::lock_guard lock{ _mutex };
        return _active;
    }

    void MasterSlaveManager::Deactivate()
    {
        std::lock_guard lock{ _mutex };
        if (_masterConnection)
        {
            _masterConnection.StopNetworkListener();
            _masterConnection.Close();
            _masterConnection = nullptr;
        }
        _slavePanes.clear();
        _active = false;
    }
}
