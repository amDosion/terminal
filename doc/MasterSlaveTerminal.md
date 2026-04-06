# Master-Slave Terminal Architecture

## Overview

The Master-Slave Terminal system enables a primary (master) terminal to command
and monitor multiple secondary (slave) terminals. Slaves can be local split panes
or remote terminals connected over a LAN.

## Architecture

```
                    ┌──────────────────────────────────────────┐
                    │        Windows Terminal Tab               │
                    │                                          │
                    │  ┌──────────────┬───────────────────┐   │
                    │  │ MASTER Pane  │ SLAVE Pane [S1]   │   │
                    │  │              │ (powershell)       │   │
                    │  │ @S1 dir      │ > dir              │   │
                    │  │ @all cls     │ > ...              │   │
                    │  │ @S1,S2 get   ├───────────────────┤   │
                    │  │ @list        │ SLAVE Pane [S2]   │   │
                    │  │              │ (bash/wsl)         │   │
                    │  │ [S1] output  │ > ...              │   │
                    │  │ [S2] output  │                    │   │
                    │  │ [S3] output  │                    │   │
                    │  └──────────────┴───────────────────┘   │
                    │                                          │
                    └──────────────┬───────────────────────────┘
                                   │ TCP (port 9876)
                    ┌──────────────┴───────────────────────────┐
                    │        LAN Slave Connections              │
                    │                                          │
                    │  [S3] 192.168.1.10 "DevBox"              │
                    │  [S4] 192.168.1.20 "TestServer"          │
                    └──────────────────────────────────────────┘
```

## Components

### 1. MasterConnection (`TerminalConnection/MasterConnection.h/cpp`)

Wraps the master's own shell connection and adds:
- **@ID command parsing**: Intercepts input starting with `@`
- **Slave registry**: Tracks all local and network slaves
- **Output aggregation**: Displays color-coded slave output in master pane
- **Network listener**: TCP server for accepting LAN slave connections

### 2. SlaveConnection (`TerminalConnection/SlaveConnection.h/cpp`)

Wraps a slave pane's connection to:
- Forward output to both the local pane AND the master
- Accept commands routed from the master

### 3. NetworkSlaveClient (`TerminalConnection/NetworkSlaveClient.h/cpp`)

Runs on remote machines to connect to a master:
- TCP client connecting to master's listener
- Receives commands and displays them locally
- Sends output back to master

### 4. MasterSlaveManager (`TerminalApp/MasterSlaveManager.h/cpp`)

Singleton that integrates with the Pane/Tab system:
- Tracks pane-to-slave-ID mappings
- Manages lifecycle of master-slave relationships

## Command Syntax

| Command | Description |
|---------|-------------|
| `@S1 dir` | Send `dir` to slave S1 |
| `@S1,S2 ipconfig` | Send `ipconfig` to slaves S1 and S2 |
| `@all cls` | Send `cls` to ALL connected slaves |
| `@* hostname` | Alias for @all |
| `@list` / `@ls` | List all registered slaves with status |
| `@help` / `@?` | Show command reference |

## Network Protocol

Binary packet format over TCP:

```
┌─────────┬──────────┬──────┬────────────┬──────────────┐
│ Magic   │ Version  │ Type │ PayloadLen │ Payload      │
│ 4 bytes │ 2 bytes  │ 1 b  │ 4 bytes   │ N bytes      │
│ 'MSLV'  │ 0x0001   │      │            │ UTF-16       │
└─────────┴──────────┴──────┴────────────┴──────────────┘
```

Packet types:
- `0x01` Handshake (slave -> master, payload: display name)
- `0x02` HandshakeAck (master -> slave, payload: assigned ID)
- `0x10` Command (master -> slave, payload: command text)
- `0x20` Output (slave -> master, payload: output text)
- `0x30` Heartbeat (bidirectional)
- `0xFF` Disconnect (either direction)

## Master Console Output Format

Slave output appears with colored prefixes:

```
[master] Slave [S1] 'PowerShell' registered (local)
[master] Slave [S3] 'DevBox' connected from 192.168.1.10:52341
[master] => [S1] dir
[S1] Volume in drive C has no label.
[S1] Directory of C:\Users\dev
[S2] user@devbox:~$
[master] Broadcasting to 3 slave(s): ipconfig
```

## Usage Example

### Local Setup
1. Open Windows Terminal
2. Activate master mode on the first pane
3. Split panes - each new pane auto-registers as a slave
4. Use `@S1 command` syntax in the master pane

### LAN Setup
1. Master terminal: starts network listener on port 9876
2. Remote machines: launch NetworkSlaveClient pointing to master's IP
3. Remote terminals appear in master's slave list
4. Command them with `@S3 command` just like local slaves

### Mixed Setup
```
Master Pane:
  @list
  === Registered Slaves (4) ===
    [S1] PowerShell  (local, connected)
    [S2] WSL-Ubuntu  (local, connected)
    [S3] DevBox      (network, connected)  192.168.1.10:52341
    [S4] TestServer  (network, connected)  192.168.1.20:41022

  @all hostname
  [master] Broadcasting to 4 slave(s): hostname

  @S1,S3 Get-Process | Select -First 3
  [master] => [S1] Get-Process | Select -First 3
  [master] => [S3] (network) Get-Process | Select -First 3
```

## Files Added

```
src/cascadia/TerminalConnection/
  MasterSlaveConnection.idl      # IDL interface definitions
  MasterConnection.h/cpp         # Master-side connection wrapper
  SlaveConnection.h/cpp          # Slave-side connection wrapper
  NetworkSlaveClient.h/cpp       # LAN slave client

src/cascadia/TerminalApp/
  MasterSlaveManager.h/cpp       # Pane/Tab integration singleton
```
