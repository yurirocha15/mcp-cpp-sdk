Tools
=====

Tools are one of the core primitives in MCP. They allow an LLM to take actions
on the user's behalf, such as performing calculations, interacting with
external APIs, or managing local files.

In `mcp-cpp-sdk`, tools are defined using the `add_tool` method on the `Server`
class. Each tool requires:

- **Name**: A unique identifier for the tool.
- **Description**: A human-readable explanation of what the tool does.
- **Input Schema**: A JSON Schema object defining the input parameters. It must
  declare ``"type": "object"``, since tool arguments are always an object.
- **Handler**: A C++ function or lambda that executes the tool logic.

Using Tools
-----------

A server registers a tool with ``add_tool()``: a name, a description, an input
schema and a handler. In sync mode the handler is a plain function that returns
the result; in async mode it is a coroutine that returns
``mcp::Task<nlohmann::json>``:

.. literalinclude:: ../../examples/sync/server.cpp
   :language: cpp
   :caption: Sync mode
   :start-after: // Tools.
   :end-before: // Logging and progress.
   :dedent: 4

.. literalinclude:: ../../examples/async/server.cpp
   :language: cpp
   :caption: Async mode
   :start-after: // Tools.
   :end-before: // Logging and progress.
   :dedent: 4

``mcp::tool_params()`` writes the input schema from one ``ParamSpec`` per
argument: its name, JSON Schema type and description, and whether it is
required, which it is by default. ``{"title", "string", "Such as Dr. or Ms.",
false}`` adds an optional argument.

A client calls the tool with ``call_tool()``, through ``client.sync()`` in sync
mode and with ``co_await`` in async mode:

.. literalinclude:: ../../examples/sync/client.cpp
   :language: cpp
   :caption: Sync mode
   :start-after: // Tools.
   :end-before: // Logging and progress:
   :dedent: 4

.. literalinclude:: ../../examples/async/client.cpp
   :language: cpp
   :caption: Async mode
   :start-after: // Tools.
   :end-before: // Logging and progress:
   :dedent: 4

Basic Tool Registration
-----------------------

A tool can be registered with a synchronous handler that takes
`nlohmann::json` and returns `nlohmann::json`. A returned object made only of
``CallToolResult`` members (``content``, ``structuredContent``, ``isError``,
``_meta``) that decodes as one is sent as the result, as in the example below.
Any other value is turned into a ``CallToolResult``: a string becomes the text
block, an object becomes ``structuredContent`` with its serialization as the
text block, and anything else is serialized into the text block. An object
whose only member is an empty ``content`` array is treated as data and wrapped.

.. code-block:: cpp

   #include <mcp/mcp.hpp>

   nlohmann::json schema = {
       {"type", "object"},
       {"properties", {
           {"a", {{"type", "number"}}},
           {"b", {{"type", "number"}}}
       }},
       {"required", nlohmann::json::array({"a", "b"})}
   };

   server.add_tool("add", "Add two numbers", std::move(schema),
                   [](const nlohmann::json& args) -> nlohmann::json {
                       double a = args.at("a").get<double>();
                       double b = args.at("b").get<double>();
                       std::string text = "Result: " + std::to_string(a + b);
                       return {{"content", nlohmann::json::array(
                           {nlohmann::json{{"type", "text"}, {"text", std::move(text)}}})}};
                   });

Typed Handlers
--------------

Custom C++ structs can serve as tool input and output. Any type that implements
`to_json` and `from_json` (using `NLOHMANN_DEFINE_TYPE_INTRUSIVE` or manual
implementation) can be used.

Typed handlers have several advantages:

1. **Validation**: The SDK deserializes the incoming JSON into the struct,
   validating the presence and types of required fields.
2. **Type safety**: The handler works with native C++ types rather than
   dynamic JSON objects.
3. **Self-documentation**: The input and output structures document the tool's
   interface.

The input and output structures of a calculator tool:

.. literalinclude:: ../../examples/servers/stdio/server_stdio.cpp
   :language: cpp
   :start-after: #include <string>
   :end-before: struct GreetInput {

You then register the tool by providing these types as template arguments to
`add_tool`:

.. literalinclude:: ../../examples/servers/stdio/server_stdio.cpp
   :language: cpp
   :start-after: Server server(info, caps);
   :end-before: // Tool: greet
   :dedent: 8

The SDK uses the template parameters to wrap the handler in a layer that converts
between `nlohmann::json` and the custom types.

Async Handlers with Context
---------------------------

Many tools need to perform asynchronous work, such as network requests or
long-running computations. `mcp-cpp-sdk` supports coroutine-based handlers
returning `mcp::Task<T>`.

Handlers can also accept a `mcp::Context&` parameter to access
server-level features:

- **Logging**: Send real-time logs back to the client.
- **Progress Reporting**: Inform the client about long-running task status.
- **Cancellation**: Check if the client has requested to abort the task.

.. literalinclude:: ../../examples/servers/stdio/server_stdio.cpp
   :language: cpp
   :start-after: Uppercase the input and log
   :end-before: // Resource: config://app/settings
   :dedent: 8

Progress and Cancellation
^^^^^^^^^^^^^^^^^^^^^^^^^

A long-running tool can report progress and check for cancellation requests.

.. literalinclude:: ../../examples/features/progress_cancellation.cpp
   :language: cpp
   :start-after: // ========== TOOL REGISTRATION ==========
   :end-before: // ========== TRANSPORT & RUN ==========
   :dedent: 8

For work that outlasts a request, a tool can run as a task that the client polls
for, see :doc:`tasks`.

For more details on using the context, see :doc:`context`.

Error Handling
--------------

There are two primary ways to handle errors in tool handlers:

1. **Throwing Exceptions**: A ``std::exception`` thrown by any tool handler
   (synchronous, typed or asynchronous) is converted into a tool error result
   (``isError: true``) whose text is the exception message. An exception from
   middleware is not: it is answered as a JSON-RPC ``-32603`` error (see
   :doc:`middleware`).
2. **Explicit Error Returns**: A handler declared with
   ``Out=mcp::CallToolResult`` can return a complete result whose ``isError``
   field is ``true``. ``add_raw_tool()`` provides the equivalent low-level JSON
   escape hatch with runtime validation.

.. literalinclude:: ../../examples/features/error_handling.cpp
   :language: cpp
   :start-after: // ========== TOOL REGISTRATION ==========
   :end-before: // Tool 3: Accesses invalid argument
   :dedent: 8

A handler that throws ``mcp::RequestError`` answers the request with a JSON-RPC
error of the code, message and data it gives, instead of a tool error result.
It is for a request the handler cannot serve at all, such as one naming a
prompt or a completion argument the server does not know, and works the same in
prompt, resource and completion handlers.

Use ``isError: true`` when the tool completed normally but needs to report an
application-level failure back to the client. Either way the client receives a
normal ``tools/call`` result and the session stays open. The two kinds of error
differ:

- **Protocol Errors**: Issues like malformed JSON, invalid method names, or
  disconnected transports cause JSON-RPC level errors.
- **Application Errors**: Issues within your tool's logic (e.g., "file not found",
  "invalid input value") should usually be returned as ``isError: true`` tool
  results so the client can inspect them as normal tool output.

Tool Output Schema
------------------

A tool can provide an optional `outputSchema` in addition to the input schema.
The SDK advertises it in the tool definition, so clients know the structure of
the tool's output. A tool with an ``outputSchema`` must return
``structuredContent`` (unless the result is an error), and that content must conform to the
schema; otherwise the call fails with a JSON-RPC error (see `Schema Validation`_).

.. code-block:: cpp

   nlohmann::json output_schema = {
       {"type", "object"},
       {"properties", {
           {"result", {{"type", "number"}}}
       }}
   };

   server.add_tool<AddInput, AddOutput>(
       "add_with_output_schema",
       "Add two numbers with defined output structure",
       input_schema,
       output_schema,
       [](AddInput in) -> AddOutput { return {in.a + in.b}; }
   );

Structured Content
------------------

A tool can return structured content blocks (text, images, or embedded
resources) in a `mcp::CallToolResult`, which holds multiple content blocks.

.. literalinclude:: ../../examples/features/error_handling.cpp
   :language: cpp
   :start-after: // Tool 4: Successful tool (for comparison)
   :end-before: // ========== CLIENT SETUP ==========
   :dedent: 8

Result Content
--------------

A tool result holds a list of content blocks, and each block is one alternative
of ``ContentBlock``: ``TextContent``, ``ImageContent``, ``AudioContent``,
``ResourceLink`` or ``EmbeddedResource``. An image and an audio clip carry their
bytes base64-encoded in ``data`` with a ``mimeType``; an embedded resource
carries the text or blob contents of a resource. A handler that returns a
``CallToolResult`` fills ``content`` with the blocks it wants:

.. literalinclude:: ../../examples/features/rich_content.cpp
   :language: cpp
   :start-after: docs-begin: rich-tool
   :end-before: docs-end: rich-tool
   :dedent: 4

A client tells the blocks apart by the alternative each one holds. The blocks
of a result are read the same way in sync mode, where the call is
``client.sync().call_tool()``:

.. literalinclude:: ../../examples/features/rich_content.cpp
   :language: cpp
   :start-after: docs-begin: rich-tool-client
   :end-before: docs-end: rich-tool-client
   :dedent: 4

Schema Validation
-----------------

The two most recent protocol revisions (2025-11-25 and 2026-07-28) require a
server to validate tool inputs and to return structured results that conform
to the output schema. The SDK does both by default.

**At registration.** ``add_tool()`` and ``add_raw_tool()`` compile the input and
output schemas and throw ``mcp::SchemaError`` (a ``std::invalid_argument``)
naming the tool and the field when a schema cannot be used.
``SchemaError::category()`` says why:

- ``eInvalidSchema``: the schema is not a JSON object, breaks the rules of its
  dialect's metaschema, holds NaN or Infinity (which JSON cannot represent), has a
  ``pattern`` that is not a regular expression, or (for ``inputSchema``) does
  not declare ``"type": "object"``, or a tool input schema holds an invalid
  ``x-mcp-header`` annotation.
- ``eUnsupportedDialect``: ``$schema`` names a dialect the SDK does not
  implement.
- ``eUnresolvedRef``: a ``$ref`` points outside the document.
- ``eUnsupportedPattern``: a ``pattern`` or ``patternProperties`` key is one the
  linear-time matcher cannot run, such as a lookahead, or the schema's patterns
  exceed the matcher's size limits. Patterns are checked after everything else,
  so a schema refused for this reason has no other problem.

**Dialects.** A schema without ``$schema`` is JSON Schema 2020-12, the default
the specification sets. ``$schema`` may also name 2019-09, draft-07, draft-06 or
draft-04.

**References.** ``$ref`` resolves within the document (JSON Pointer fragments,
anchors, subschemas identified by ``$id``). A ``$ref`` to the whole metaschema
of a supported dialect checks the value as a schema of that dialect. Anything else, such as an ``http:`` or ``file:`` URI or a
relative file name, is refused; the SDK never fetches a schema.

**Patterns.** ``pattern`` and ``patternProperties`` use a linear-time matcher
for the ECMA-262 subset JSON Schema recommends. Backreferences, lookaround and
Unicode property escapes (``\p{...}``) are not supported, and a schema using
them is refused as ``eUnsupportedPattern``. So is a pattern that is longer than
65,536 bytes, nests groups more than 64 levels deep, repeats more than 10,000 times
in one ``{n,m}``, or compiles to more than 20,000 matcher instructions; a counted repetition compiles to one
copy of its operand per repetition, so ``^.{1,2000}$`` is well within the limit.
The patterns of one schema may compile to 1,000,000 instructions in all
(``SchemaOptions::max_pattern_instructions``). A pattern that is not a regular
expression at all, such as ``(`` or ``[z-a]``, makes the schema invalid. A
client still lists a tool whose schema uses such a pattern.

**Arguments.** Each ``tools/call`` checks the arguments against the input schema
just before the handler would run, after any middleware. Arguments that do not
conform are answered with an ``isError: true`` result whose text lists the
violations (``Invalid arguments: /quantity: ...``), and the handler does not
run. ``Server::invoke_tool()`` applies the same check.

**Structured results.** A successful result's ``structuredContent`` is checked
against the ``outputSchema``. A result that does not conform is a fault in the
tool and is answered with ``Internal error (-32603)`` naming the violations.
A NaN or Infinity in the result is checked as the ``null`` it would be sent as.
Error results are not checked.

**Turning checks off.** An application that validates on its own can turn
either check off before ``run()``; ``tool_validation_stats()`` counts the calls
each check refused:

.. code-block:: cpp

   mcp::ToolValidationOptions validation;
   validation.validate_arguments = false;
   validation.validate_structured_content = true;
   server.set_tool_validation(validation);

   auto stats = server.tool_validation_stats();
   // stats.argument_rejections, stats.structured_content_rejections

**Limits.** Validation is bounded so that neither a schema nor a value can
exhaust the stack or take time exponential in its size. A value nested deeper
than 64 levels is invalid (``SchemaOptions::max_instance_depth``). At most 192
subschemas are evaluated one inside another, ``$ref`` targets included, which a
schema recursing through ``anyOf``, ``items``, ``allOf`` and ``$ref`` at every
level reaches at 48 levels of the value. The evaluation work allowed grows with
the size of the value times the size of the schema, up to 256 million units
(``SchemaOptions::max_evaluation_work``); a value's size counts its nodes,
their nesting, the property names above them
and its text. When no branch of ``anyOf`` or ``oneOf`` matches, a few
violations of the first branch are reported with it. Pattern matching runs in time
linear in the text, but a pattern that keeps many alternatives open at once,
such as an unanchored ``.{1,1000}x``, costs thousands of steps per character, so
matching has its own budget: 16 million steps plus 64 for every byte of string
and property name in the value (``SchemaOptions`` sets both for a
``CompiledSchema``). Typical patterns take a handful of steps per
byte. A value that exceeds a limit is reported invalid with ``validation
stopped: ...``. A schema that exceeds a limit even for a trivial value, such as
``{"$ref": "#"}``, is refused at registration. Schema documents may nest up to
64 levels.

**Evaluation.** Every schema, in each of the five dialects, is evaluated
directly on the ``nlohmann::json`` value, without copying it. Violation messages
are written for people and their wording may change.

**On the client.** ``Client::list_tools()`` lists every tool the server names.
It compiles each ``outputSchema`` and reports one it cannot use through
``ClientOptions::on_tool_schema_error``; ``inputSchema`` is the server's to
enforce, so the client does not compile it. ``Client::call_tool()`` checks a
successful result's ``structuredContent`` against the tool's listed
``outputSchema`` and throws ``mcp::StructuredContentError`` when it does not
conform. Calling a tool whose ``outputSchema`` is invalid, in an unsupported
dialect or has a ``$ref`` outside the document throws that ``mcp::SchemaError``
without sending the request; an ``outputSchema`` that only uses a pattern the
matcher cannot run leaves that tool's results unchecked.
``ClientOptions::validate_tool_schemas = false`` turns all of this off.

``mcp::CompiledSchema`` (``mcp/protocol/schema.hpp``) is the validator behind
all of this and can be used directly:

.. code-block:: cpp

   auto schema = mcp::CompiledSchema::compile(
       {{"type", "object"}, {"required", {"id"}}});
   auto result = schema.validate({{"name", "x"}});
   // result.valid == false; result.violations[0].message names "id"

``examples/features/schema_validation.cpp`` runs these checks end to end over an
in-memory transport: refusals at registration, an argument violation, a
structured result refused by the server, the same result refused by the client
when the server's check is off, and the counters.

Changing Tools While Serving
----------------------------

``add_tool()`` and ``remove_tool()``, and the matching calls for prompts,
resources and resource templates, may be called while the server serves
requests. ``change_catalog()`` runs a function and makes the changes it makes
take effect together: a request is served from the catalog as it was before the
change or after it, and a request already running keeps the entries it started
with. Each page of a paginated list is a request of its own, so the pages of one
list can come from both sides of a change, and each page starts after the last
entry of the page before it, so a change does not shift the entries after it. The schemas of the tools it adds are
compiled as they are added, before anything changes, and when the function
throws, nothing changes. From its first request on, a server can register a kind
of entry only when it declares the matching capability, so declare it, with
``listChanged`` set, in the capabilities the server is constructed with. Clients
learn of the change from ``notify_tools_list_changed()`` and the other
list-changed notifications, sent after the change returns:

.. literalinclude:: ../../examples/features/notifications_subscriptions.cpp
   :language: cpp
   :start-after: // ========== CHANGE THE CATALOG ==========
   :end-before: // ========== SERVER SENDS, CLIENT READS ==========
   :dedent: 20

See Also
--------

- :doc:`context` for details on logging and progress.
- :doc:`index` for an overview of core concepts.
