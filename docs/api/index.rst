API Reference
=============

The reference is generated from the source code documentation with Doxygen and
Breathe.

Overview
--------

* **mcp::Server** - MCP server implementation for hosting tools, resources, and prompts
* **mcp::Client** - MCP client implementation for connecting to servers
* **mcp::SyncServer** / **mcp::SyncClient** - Blocking calls, from ``sync()``
* **mcp::Endpoint** - The server a ``Client`` launches or connects to
* **mcp::Runtime** - An event loop, or a pool of threads for handlers
* **mcp::ITransport** - Transport abstraction for communication (stdio, WebSocket, Streamable HTTP)
* **mcp::HttpClientTransport** / **mcp::HttpServerTransport** - Streamable HTTP transport implementations
* **mcp::StreamableHttpSessionManager** - Multi-session HTTP endpoint manager
* **mcp::Context** - Execution context providing logging and reverse RPC
* **mcp::Task<T>** - Coroutine return type for async operations
* **mcp::auth::Authenticator** - Abstract interface for token providers
* **mcp::RequestId** - JSON-RPC request identifier wrapper
* **Protocol Types** - Request/response types for JSON-RPC messages
* **mcp::auth** - OAuth 2.1 helpers, discovery client, token store, and authenticated transport wrapper
* **<mcp/c/mcp.h>** - The C API, for C programs and C++ programs of any standard

Core Classes
------------

Server
^^^^^^

.. doxygenclass:: mcp::Server
   :members:
   :undoc-members:

Client
^^^^^^

.. doxygenclass:: mcp::Client
   :members:
   :undoc-members:

Blocking Calls
^^^^^^^^^^^^^^

.. doxygenclass:: mcp::SyncServer
   :members:
   :undoc-members:

.. doxygenclass:: mcp::SyncClient
   :members:
   :undoc-members:

.. doxygenclass:: mcp::SyncTaskHandle
   :members:
   :undoc-members:

.. doxygenclass:: mcp::SyncSubscription
   :members:
   :undoc-members:

Endpoint
^^^^^^^^

.. doxygenclass:: mcp::Endpoint
   :members:
   :undoc-members:

Runtime
^^^^^^^

.. doxygenclass:: mcp::Runtime
   :members:
   :undoc-members:

Context
^^^^^^^

.. doxygenclass:: mcp::Context
   :members:
   :undoc-members:

Transport Interface
^^^^^^^^^^^^^^^^^^^

.. doxygenclass:: mcp::ITransport
   :members:
   :undoc-members:

HTTP Transports
^^^^^^^^^^^^^^^

.. doxygenclass:: mcp::HttpClientTransport
   :members:
   :undoc-members:

.. doxygenclass:: mcp::HttpServerTransport
   :members:
   :undoc-members:

.. doxygenclass:: mcp::StreamableHttpSessionManager
   :members:
   :undoc-members:

Authentication
^^^^^^^^^^^^^^

.. doxygenclass:: mcp::auth::OAuthHttpClient
   :members:
   :undoc-members:

.. doxygenclass:: mcp::auth::OAuthDiscoveryClient
   :members:
   :undoc-members:

.. doxygenclass:: mcp::auth::OAuthClientTransport
   :members:
   :undoc-members:

.. doxygenclass:: mcp::auth::InMemoryTokenStore
   :members:
   :undoc-members:

.. doxygenclass:: mcp::auth::Authenticator
   :members:
   :undoc-members:

.. doxygenclass:: mcp::auth::OAuthAuthenticator
   :members:
   :undoc-members:

Core Types
----------

Task<T>
^^^^^^^

.. doxygenclass:: mcp::Task
   :members:

Executor
^^^^^^^^

.. doxygenclass:: mcp::Executor
   :members:

Protocol Types
--------------

The SDK includes typed protocol and supporting types for its implemented MCP
surface. They are available through the generated index below, which avoids
duplicating the class-level API sections above. The pinned conformance results,
not this index, are the source of truth for current protocol coverage.

RequestId
^^^^^^^^^

.. doxygenstruct:: mcp::RequestId
   :members:
   :undoc-members:

C API
-----

See :doc:`/guides/c-api` for how the functions fit together.

.. doxygenfile:: mcp.h

Complete Index
--------------

For a complete alphabetical index of all classes, functions, and types, use
the generated Sphinx index and search UI in the built documentation.
