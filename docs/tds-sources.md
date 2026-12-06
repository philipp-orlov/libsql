# Sources of the TDS server

The TDS server (`src/tds/protocol.cpp`, `src/tds/server.cpp`) follows the published specification [MS-TDS]:
Tabular Data Stream Protocol, of the Microsoft Open Specifications. The server is compatible with SQL Server clients.
It is not an implementation of SQL Server. libsql is not affiliated with or endorsed by Microsoft. "SQL Server" and
"T-SQL" are trademarks of Microsoft.

## Sections that the code gives by number

| Section | What the code takes from it |
|---|---|
| 2.2.5.2.3 | Values of partially length-prefixed (PLP) types: a total length, then chunks. |
| 2.2.5.5 | The bytes of a value of each data type. |
| 2.2.5.6 | TYPE_INFO. |
| 2.2.6.4 | LOGIN7: the fixed part of 94 bytes and the strings that it points at. |
| 2.2.6.5 | PRELOGIN: the option headers and the option data. |
| 2.2.6.6 | RPC Request: ALL_HEADERS, and the calls with their batch flags. |

## Other parts of [MS-TDS] that the code follows

- The packet header: the packet types and the status bits (end of message, ignore, reset connection).
- The messages from the client: SQL Batch, Attention, Transaction Manager Request, and the TLS handshake inside
  PRELOGIN packets (TDS 7.x).
- The tokens to the client: LOGINACK, FEATUREEXTACK, ENVCHANGE, COLMETADATA, ROW, RETURNSTATUS, RETURNVALUE, INFO,
  ERROR, DONE, DONEPROC and DONEINPROC.
- The TDS versions 7.2, 7.3, 7.4 and 8.0, and the collation of the texts that the server sends.

## Other specifications

- TLS 1.2 (RFC 5246) for TDS 7.x, and TLS 1.2 or 1.3 (RFC 8446) for TDS 8.0, through OpenSSL.
- ALPN (RFC 7301) with the protocol name `tds/8.0`.
