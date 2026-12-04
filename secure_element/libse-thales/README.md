# Libse-thales Documentation

Middleware library for communication with Thales Secure Elements using T=1 protocol over SPI.

## Constants

| Constant | Value | Description |
|----------|-------|-------------|
| `MUTEX_LOCK_TIMEOUT` | 5 | Timeout in seconds for mutex locking - for multithreading only (`MULTI_THREADING` compilation variable) |
| `FREQUENCY` | 5000000 | Default SPI frequency (5 MHz) |
| `FREQUENCY_MAX` | 20000000 | Maximum SPI frequency (20 MHz) |
| `FREQUENCY_MIN` | 1000000 | Minimum SPI frequency (1 MHz) |
| `DEFAULT_DEVICE_NODE` | "/dev/node" | Default device node |
| `IFSC_DEFAULT` | 32 bytes | Default Information Field Size for Card - Dynamic value negotiated with eSE |
| `BWT_DEFAULT` | 300 ms | Default Block Waiting Time - Dynamic value negotiated with eSE |
| `MAX_RETRIES` | 3 | Maximum number of retries for failed transmissions |
| `WTX_MAX_VALUE` | 1 | Maximum Waiting Time Extension multiplier |
| `MAX_WTX_ROUNDS` | 200 | Maximum number of consecutive WTX requests |
| `POLLING_MS`| 1 | Polling time |


### GP Specifics

| Parameter | Value/Description |
|-----------|-------------------|
| **LOG_TAG_LIBSE** | `THALES_LIBSE_GP` |
| **ESE_NAD** | `0x29` |
| **IRQ Mode** | GPIO support for interrupt handling - compilation variable `IRQ_MODE` |
| **Transport** | SPI, I3C |
| **IFSD_DEFAULT** | 254 bytes - Default Information Field Size for Device |


### Legacy Specifics

| Parameter | Value/Description |
|-----------|-------------------|
| **LOG_TAG_LIBSE** | `THALES_LIBSE_LEGACY` |
| **ESE_NAD** | `0x12` |
| **IRQ Mode** | Not supported |
| **Transport** | SPI only |
| **IFSD_DEFAULT** | 32 bytes - Default Information Field Size for Device |


### Log Levels

| Level | Value | Description |
|-------|-------|-------------|
| Error | 0 | Error messages only |
| Warning | 1 | Warnings |
| Notice | 2 | Notices (default level) |
| Info | 3 | Information |
| Debug | 4 | Detailed debug |


### T=1 Block Types & Requests

| Request Type | Code | Description |
|--------------|------|-------------|
| `T1_REQUEST_RESYNC` | 0x00 | Resynchronization request |
| `T1_REQUEST_IFS` | 0x01 | Information Field Size negotiation |
| `T1_REQUEST_ABORT` | 0x02 | Abort current operation |
| `T1_REQUEST_WTX` | 0x03 | Waiting Time Extension request |
| `T1_REQUEST_CIP` | 0x04 | Command interface parameter (GP only) |
| `T1_REQUEST_RESET` | 0x05 | Custom RESET (Legacy only) |
| `T1_REQUEST_RELEASE` | 0x06 | Release request (GP only) |
| `T1_REQUEST_SWR` | 0x0F | Software Reset (GP only) |

## License

Copyright ©2017-2026 Thales. All Rights Reserved.
Licensed under Apache License 2.0
