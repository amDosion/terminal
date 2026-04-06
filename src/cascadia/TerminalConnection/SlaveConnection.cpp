// Copyright (c) Microsoft Corporation.
// Licensed under the MIT license.

#include "pch.h"
#include "SlaveConnection.h"
#include "SlaveConnection.g.cpp"

namespace winrt::Microsoft::Terminal::TerminalConnection::implementation
{
    SlaveConnection::SlaveConnection(ITerminalConnection wrappedConnection, winrt::hstring slaveId) :
        _wrappedConnection(std::move(wrappedConnection)),
        _slaveId(slaveId)
    {
    }

    void SlaveConnection::Initialize(const Windows::Foundation::Collections::ValueSet& settings)
    {
        _wrappedConnection.Initialize(settings);
    }

    void SlaveConnection::Start()
    {
        // Hook into the wrapped connection's output
        _outputRevoker = _wrappedConnection.TerminalOutput(
            winrt::auto_revoke,
            [weak = get_weak()](const winrt::array_view<const char16_t> output) {
                if (auto self = weak.get())
                {
                    // Forward output to the local pane (so the slave pane still shows output)
                    self->TerminalOutput.raise(output);

                    // Also notify master about this output
                    auto outputStr = std::wstring(output.begin(), output.end());
                    auto args = winrt::make<SlaveOutputEventArgs>(
                        winrt::hstring(self->_slaveId), winrt::hstring(outputStr));
                    self->OutputForMaster.raise(*self, args);
                }
            });

        _stateRevoker = _wrappedConnection.StateChanged(
            winrt::auto_revoke,
            [weak = get_weak()](auto&& /*sender*/, auto&& /*args*/) {
                if (auto self = weak.get())
                {
                    self->StateChanged.raise(*self, nullptr);
                }
            });

        _wrappedConnection.Start();
        _transitionToState(ConnectionState::Connected);
    }

    void SlaveConnection::WriteInput(const winrt::array_view<const char16_t> data)
    {
        _wrappedConnection.WriteInput(data);
    }

    void SlaveConnection::Resize(uint32_t rows, uint32_t columns)
    {
        _wrappedConnection.Resize(rows, columns);
    }

    void SlaveConnection::Close()
    {
        _outputRevoker.revoke();
        _stateRevoker.revoke();
        if (_wrappedConnection)
        {
            _wrappedConnection.Close();
        }
        _transitionToState(ConnectionState::Closed);
    }

    winrt::hstring SlaveConnection::SlaveId() const
    {
        return winrt::hstring(_slaveId);
    }
}
