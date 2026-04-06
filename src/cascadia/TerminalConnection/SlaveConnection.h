// Copyright (c) Microsoft Corporation.
// Licensed under the MIT license.
//
// SlaveConnection: Wraps an existing ITerminalConnection to act as a slave.
// Intercepts output and forwards it to the master terminal.

#pragma once

#include "SlaveConnection.g.h"
#include "BaseTerminalConnection.h"

namespace winrt::Microsoft::Terminal::TerminalConnection::implementation
{
    struct SlaveConnection : SlaveConnectionT<SlaveConnection>,
                             BaseTerminalConnection<SlaveConnection>
    {
    public:
        SlaveConnection(ITerminalConnection wrappedConnection, winrt::hstring slaveId);
        ~SlaveConnection() = default;

        // ITerminalConnection
        void Initialize(const Windows::Foundation::Collections::ValueSet& settings);
        void Start();
        void WriteInput(const winrt::array_view<const char16_t> data);
        void Resize(uint32_t rows, uint32_t columns);
        void Close();

        winrt::hstring SlaveId() const;

        // Events
        til::event<TerminalOutputHandler> TerminalOutput;
        til::typed_event<SlaveConnection, SlaveOutputEventArgs> OutputForMaster;

    private:
        ITerminalConnection _wrappedConnection{ nullptr };
        ITerminalConnection::TerminalOutput_revoker _outputRevoker;
        ITerminalConnection::StateChanged_revoker _stateRevoker;
        std::wstring _slaveId;
    };
}

namespace winrt::Microsoft::Terminal::TerminalConnection::factory_implementation
{
    BASIC_FACTORY(SlaveConnection);
}
