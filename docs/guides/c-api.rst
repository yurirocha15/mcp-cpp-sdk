C API
=====

``<mcp/c/mcp.h>`` gives C programs, and C++ programs of any standard, the SDK's
servers and clients. The header compiles as C99 and as C++98, and a program that
includes it needs neither C++20 nor the headers of the SDK's dependencies. Its
functions are part of the SDK library, beside the C++ API.

A server offers tools, text resources and text prompts over stdio or
Streamable HTTP. Inside a callback it can check for cancellation, report
progress, log and ask the user a question through a form. A client calls tools,
lists and reads what the server offers, receives notifications and log messages,
and answers the server's questions. Tasks, completions, sampling, roots,
URL-mode elicitation, resource subscriptions on the client, OAuth, custom
transports and binary content need the C++ API.

Linking
-------

A CMake program links ``mcp::c_shared`` or ``mcp::c_static``
(see :doc:`/installation/cmake`):

.. code-block:: cmake

   find_package(mcp-cpp-sdk CONFIG REQUIRED)
   add_executable(greeter server.c)
   target_link_libraries(greeter PRIVATE mcp::c_shared)

Other build systems use ``pkg-config --cflags --libs mcp-cpp-sdk``, or
``mcp-cpp-sdk-static`` for the static library. Before 1.0 the library's ABI
changes with every release, so a program is relinked for each one (see
``VERSIONING.md``).

The C targets pass neither C++20 nor the include paths of the SDK's
dependencies to the program. The dependencies must be installed all the same:
``find_package(mcp-cpp-sdk)`` looks for Boost, nlohmann/json and OpenSSL, and
the pkg-config files require those of nlohmann/json and OpenSSL.

Conventions
-----------

* Every function that can fail returns an ``mcp_status``. After a failure,
  ``mcp_last_error_message()``, ``mcp_last_error_code()`` and
  ``mcp_last_error_data()`` describe it, on the thread that made the call. A
  JSON-RPC error from the peer is ``MCP_REQUEST_ERROR``, with the error's code.
  A server's answer that the client cannot use, such as a result not of the
  shape of its method's result, is ``MCP_INVALID_ANSWER``.
* Strings are NUL-terminated UTF-8. The SDK copies each one it is given, and
  refuses one that is not well-formed UTF-8 with ``MCP_INVALID_ARGUMENT``, except
  the command of ``mcp_client_create_stdio()``.
* JSON is passed as text, which a program reads and writes with the JSON library
  it already uses: tool arguments, schemas and results. JSON text given to the
  SDK nests arrays and objects at most 64 levels deep. A result is what the SDK
  read of the server's answer, so a member the SDK does not model, such as the
  annotations of a content block, is not in it.
* A string returned through a ``char**`` is freed with ``mcp_string_free()``, and
  a tool result with ``mcp_tool_result_free()``.
* Callbacks receive the ``user_data`` pointer they were registered with, and must
  not throw a C++ exception or ``longjmp`` out of the SDK.

Server
------

``examples/c/server.c`` builds as ``example-c-server``. It serves stdio, or HTTP
on the port given on its command line:

.. literalinclude:: ../../examples/c/server.c
   :language: c
   :start-at: #include

Tool, resource and prompt callbacks run on the server's callback threads, four
unless ``mcp_server_set_callback_threads()`` says otherwise, and never on its
event loop. They may block, and several may run at once. The bearer validator
and the deprecation callback run on the SDK's own threads instead, so they
must return quickly. Registrations and settings come before the first run.
``mcp_server_stop()`` works from any thread, a callback included, and
``mcp_server_destroy()`` stops the server and waits for its runs and callbacks
to return.

Questions to the User
^^^^^^^^^^^^^^^^^^^^^

``mcp_ctx_elicit_form()`` sends a form to the client and blocks until the user
answers. On ``MCP_OK`` the action says whether the user accepted, declined or
cancelled; accepted content has been checked against the requested schema. The
other statuses say what happened instead:

``MCP_ABANDONED``
   The request is over: the client cancelled it or went away, the question
   timed out in a 2026-07-28 session, or the server is stopping. Return from the
   callback without doing more work. A 2026-07-28 session does not send its
   result; an older session may still send it.
``MCP_UNSUPPORTED``
   The client did not declare form elicitation. Nothing was sent.
``MCP_NO_ANSWER``
   In a session older than 2026-07-28, the client answered with an error or did
   not answer in time.
``MCP_INVALID_ANSWER``
   The answer is malformed, or its content does not match the requested schema.
``MCP_BUSY``
   As many callbacks as ``mcp_server_set_max_waiting()`` allows already wait for
   an answer. Nothing was sent.

After any of them but ``MCP_ABANDONED`` the request goes on, and the callback
can still set a result. A waiting callback holds its callback thread, and
``mcp_server_set_question_timeout_ms()`` bounds how long a question waits. A
limit on waiting callbacks below the number of callback threads keeps the other
threads for requests that do not wait. The default limit is one less than the
callback threads, and at least 1, so a server with one callback thread lets a
waiting callback hold it.

Client
------

``examples/c/client.c`` launches the server above over stdio, calls its two tools
and answers the question the second one asks:

.. literalinclude:: ../../examples/c/client.c
   :language: c
   :start-at: #include

``mcp_client_connect()`` asks the server which protocol revision it speaks.
``mcp_client_set_protocol()`` chooses instead: ``"legacy"`` for a server that
fails on the ``server/discover`` request the client asks with, or one revision,
such as ``"2025-06-18"``. A connect that failed can be made again on the same
client. On POSIX systems the first connect that starts a server process sets the
program's ``SIGPIPE`` to ignored, when it is at its default, and does not put it
back, so that a write to a server that has exited fails instead of ending the
program.

A client can be used from several threads at once, but not while
``mcp_client_destroy()`` runs: close the client with ``mcp_client_close()``,
which ends the calls in progress, let them return, and destroy it then.
Notification and log callbacks run on the client's event loop thread, before
the result of the request that caused them, so they must return quickly and
must not make a blocking call on the same client. The elicitation callback runs
on a thread of its own, one request at a time, and may block while the user
answers.

Logging
-------

``mcp_ctx_log()``, ``mcp_client_on_log()`` and ``mcp_client_set_log_level()``
belong to logging, which protocol revision 2026-07-28 deprecates. They carry the
same compiler warning as the C++ logging functions, and
``MCP_DISABLE_DEPRECATION_ATTRIBUTES`` turns it off in the same way (see
:doc:`deprecations`). ``mcp_server_on_deprecation()`` and
``mcp_client_on_deprecation()`` receive the run-time notices instead of standard
error.

The reference of every function is in :doc:`/api/index`.
