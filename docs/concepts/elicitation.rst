Elicitation
===========

Elicitation is a mechanism that allows a server to request additional information from the user during the execution of a tool, resource, or prompt. While traditional MCP interactions are client-initiated, elicitation enables a "reverse RPC" pattern where the server pauses execution to ask for missing data, confirmation, or credentials.

Key features include:

- **Server-Initiated**: The server triggers the request via the ``Context`` object.
- **Asynchronous**: Execution pauses until the user responds or the request times out.
- **Structured**: Supports both form-based input (with JSON Schema validation) and URL-based redirects.

Using Elicitation
-----------------

A tool asks the user a question with ``ctx.elicit()`` and awaits the answer, so
its handler is a coroutine in both modes, and so is the client's handler, which
``on_elicitation()`` registers. A real client shows the form to its user and
returns what they entered, or declines:

.. literalinclude:: ../../examples/sync/server.cpp
   :language: cpp
   :start-after: // Elicitation:
   :end-before: // Sampling:
   :dedent: 4

.. literalinclude:: ../../examples/sync/client.cpp
   :language: cpp
   :start-after: // Elicitation:
   :end-before: // Sampling:
   :dedent: 4

The tool is called like any other, through ``client.sync()`` in sync mode and
with ``co_await`` in async mode (see :doc:`tools`).

Server-side Elicitation
-----------------------

A server-side handler can initiate elicitation using the :doc:`context` object's ``elicit()`` method. This method is available in any async handler that accepts a ``Context&``.

.. literalinclude:: ../../examples/features/elicitation.cpp
   :language: cpp
   :start-after: server.add_tool<nlohmann::json, nlohmann::json>(
   :end-before: // ========== TRANSPORT & RUN ==========
   :dedent: 12

The ``elicit()`` method takes an ``ElicitRequestParams`` object and returns a ``Task<ElicitResult>``.

How the question reaches the client depends on the protocol revision of the
session. In a session of 2025-11-25 or earlier the server sends an
``elicitation/create`` request. In a 2026-07-28 session the server cannot send
requests, so for a ``tools/call``, ``prompts/get`` or ``resources/read`` it
answers with an ``input_required`` result that holds the question, and the
client retries the request with the answer. Your handler and your client code
are the same in both cases. See :doc:`protocol`. If the client did not declare
the capability the question needs, in the 2026-07-28 request or in the
session's initialize request, the question is not sent and the request is
answered with ``g_MISSING_REQUIRED_CLIENT_CAPABILITY``. In a session,
``elicit()`` throws that error as a ``RequestError``, which the handler may
catch to go on without an answer.

Form-based Elicitation
----------------------

Form-based elicitation (``ElicitRequestFormParams``) allows the server to request specific data fields defined by a JSON Schema. The client is responsible for rendering an appropriate UI (e.g., a dialog with input fields) and validating the user's input against the schema.

``requestedSchema`` is JSON, so a schema written by hand works:

.. code-block:: cpp

   ElicitRequestFormParams form_params;
   form_params.message = "Please provide your contact information";
   form_params.requestedSchema = nlohmann::json{
       {"type", "object"},
       {"properties", {
           {"name", {{"type", "string"}, {"title", "Full Name"}}},
           {"email", {{"type", "string"}, {"title", "Email Address"}}}
       }},
       {"required", nlohmann::json::array({"name", "email"})}
   };

   auto result = co_await ctx.elicit(form_params);

Typed Schemas
~~~~~~~~~~~~~

``ElicitationSchema`` builds the same object from typed fields, one struct for
each primitive type the specification defines:

.. list-table::
   :header-rows: 1

   * - Type
     - Schema
   * - ``StringSchema``
     - ``type: "string"`` with ``minLength``, ``maxLength``, ``format`` and ``default``
   * - ``NumberSchema``
     - ``type: "number"``, or ``"integer"`` with ``integer = true``; ``minimum``, ``maximum``, ``default``
   * - ``BooleanSchema``
     - ``type: "boolean"`` with ``default``
   * - ``EnumSchema``
     - single select, ``enum`` (``enumNames`` is the legacy way to label the values)
   * - ``TitledEnumSchema``
     - single select, ``oneOf`` of ``const`` and ``title``
   * - ``MultiSelectEnumSchema``
     - ``type: "array"`` of ``enum`` values, with ``minItems`` and ``maxItems``
   * - ``TitledMultiSelectEnumSchema``
     - ``type: "array"`` of ``anyOf`` ``const`` and ``title``

``PrimitiveSchemaDefinition`` is the ``std::variant`` of these types. A field
is added with its name and, as the last argument, whether the user must fill it
in:

.. code-block:: cpp

   ElicitationSchema form;
   form.add("name", StringSchema{.title = "Full Name", .minLength = 1}, true)
       .add("color", TitledEnumSchema{.options = {{"#f00", "Red"}, {"#0f0", "Green"}}})
       .add("topics", MultiSelectEnumSchema{.enumValues = {"bugs", "docs"}});

   ElicitRequestFormParams form_params;
   form_params.message = "Tell us about you";
   form_params.requestedSchema = form;

``to_titled(EnumSchema)`` turns an ``EnumSchema`` that has ``enumNames`` into a
``TitledEnumSchema``. ``ElicitationSchema::from_json_schema()`` reads a
requested schema back into fields, and throws ``std::invalid_argument`` for
one that is not a flat object of the primitive types above, or whose
``minLength``, ``maxLength``, ``minItems`` or ``maxItems`` is not a
non-negative integer. The properties of a JSON object have no order on the
wire, so the order in which fields were added is not preserved in the JSON
form or when a schema is read back; ``fields()`` lists them in the order they
were added only for a schema built in code. An ``integer`` field's bounds are
written as integers: a ``minimum`` rounds up, a ``maximum`` rounds down, a
bound beyond the 64-bit range on its open side is clamped, and a bound or
``default`` that no 64-bit integer can satisfy makes the conversion to JSON
throw ``std::invalid_argument``.

``ElicitationSchema::decode()`` checks an accepted ``content`` against the
schema (every required field present, no undeclared field, each value within
its type, bounds and options) and returns an ``ElicitedContent`` that reads
each field in its type: ``get<std::string>("name")``,
``get<std::int64_t>("age")``, ``get<double>("score")``, ``get<bool>("news")``
and ``get<std::vector<std::string>>("topics")``. It throws
``std::invalid_argument`` listing the violations when the content does not
conform. ``format`` is an annotation and is not checked.

Validating the answer
~~~~~~~~~~~~~~~~~~~~~

The specification asks clients to validate the answer against the schema they
were given, and servers to validate the data they receive.

- **Client.** When an ``on_elicitation()`` handler returns ``accept`` for a
  form request, the client checks ``content`` against the request's
  ``requestedSchema`` before sending it, in both protocol eras. Content that
  does not conform is not sent: the call of the handler fails with
  ``ElicitationContentError`` (code ``g_INVALID_PARAMS``, the violations in
  ``data()``). A legacy ``elicitation/create`` request is then answered with a
  JSON-RPC error, so the server's ``ctx.elicit()`` call throws. In a
  2026-07-28 session the question came back in the result of the application's
  own call, which then throws ``ElicitationContentError``. Set
  ``ClientOptions::validate_elicitation_content`` to ``false`` for an
  application that validates the content itself. The check covers handlers
  registered with ``on_elicitation()``, not one registered for
  ``"elicitation/create"`` with ``on_request()``. A schema the SDK cannot
  compile (an unsupported dialect, say) leaves the content unchecked.
- **Server.** ``Context::elicit()`` checks the accepted form content against
  the request's ``requestedSchema`` before it returns, and throws
  ``std::runtime_error`` listing the violations when it does not conform. Set
  ``InputOptions::validate_content`` to ``false`` to receive the answer as sent. An answer to
  a URL request carries no content and is not checked.

URL-based Elicitation
---------------------

URL-based elicitation (``ElicitRequestURLParams``) is used when the user needs to perform an action on an external website, such as completing an OAuth flow or verifying their identity.

.. literalinclude:: ../../examples/features/url_elicitation.cpp
   :language: cpp
   :start-after: docs-begin: url-tool
   :end-before: docs-end: url-tool
   :dedent: 4

``elicitationId`` is optional. For a session of an earlier revision,
``ctx.elicit()`` generates one when you leave it unset. A 2026-07-28 question
carries none: the server removes it from the question it sends.

Completing a URL elicitation
~~~~~~~~~~~~~~~~~~~~~~~~~~~~

In a session of protocol revision 2025-11-25 whose client declares URL mode
(``ClientCapabilities::ElicitationCapability::url``), the server can tell the
client that the user has finished the step on the other site, with
``notifications/elicitation/complete``. Earlier revisions do not have the
notification, and a 2026-07-28 question has no id to complete.

- ``ctx.notify_elicitation_complete(id)`` completes an elicitation that the
  handler's own session sent.
- ``Server::notify_elicitation_complete(id)``, or
  ``server.sync().notify_elicitation_complete(id)`` from a thread of the
  application, completes it after the handler has returned, for instance from
  the code that receives the other site's callback.

Both return whether the notification was sent, and an id completes once. Over
HTTP, a client with no GET stream open receives it on its first one, and a
client that had one reads it with a GET that names ``Last-Event-ID``. The
notification goes only to the session that sent the elicitation. The server
remembers the ids its sessions sent for 24 hours, at most 4096 of them and 256
per session, the oldest going first, and forgets those of a session that ends.
An ``elicitationId`` that another session has in progress is refused:
``ctx.elicit()`` throws ``std::invalid_argument``.

A client receives the notifications with ``Client::on_elicitation_complete()``,
once for each URL elicitation it was sent. It ignores a notification that names
an id it did not receive or was already told of, as the specification asks.

.. literalinclude:: ../../examples/features/url_elicitation.cpp
   :language: cpp
   :start-after: docs-begin: url-client
   :end-before: docs-end: url-client
   :dedent: 4

.. literalinclude:: ../../examples/features/url_elicitation.cpp
   :language: cpp
   :start-after: docs-begin: url-server-complete
   :end-before: docs-end: url-server-complete
   :dedent: 4

Requiring a URL elicitation first
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

A handler that cannot answer until the user completes a URL elicitation, such as
a sign-in on a third-party site, throws ``UrlElicitationRequired`` with the
elicitations. A 2025-11-25 session gets the JSON-RPC error
``g_URL_ELICITATION_REQUIRED`` (-32042) with the elicitations in its ``data``,
for a ``tools/call`` as for any other request, and the server records their ids
as ``ctx.elicit()`` does, so ``Server::notify_elicitation_complete()`` completes
them. A session of an earlier revision and a 2026-07-28 request get what any
other exception gives, and so does an ``elicitationId`` that another session
has in progress.

A handler throws it like this:

.. literalinclude:: ../../examples/features/url_elicitation.cpp
   :language: cpp
   :start-after: docs-begin: url-required
   :end-before: docs-end: url-required
   :dedent: 4

On the client the request throws ``McpError``. ``url_elicitations_required()``
returns the elicitations it lists, and ``on_elicitation_complete()`` reports
each completion, after which the request can be sent again.

.. literalinclude:: ../../examples/features/url_elicitation.cpp
   :language: cpp
   :start-after: docs-begin: url-required-client
   :end-before: docs-end: url-required-client
   :dedent: 4

In sync mode the calls go through ``client.sync()``; the handler of
``on_elicitation()`` is a coroutine in both modes.

Client-side Handling
--------------------

Clients must register a handler to respond to elicitation requests, with ``mcp::Client::on_elicitation()``.
A client that makes calls for several callers, such as a proxy, can instead give
one 2026-07-28 call its own ``RequestOptions::input_answerer``: the questions
of that call, and of the task it follows, go to the answerer's ``answer``
function, and the call declares the answerer's ``capabilities``. A session of
an earlier revision ignores it.

.. literalinclude:: ../../examples/features/elicitation.cpp
   :language: cpp
   :start-after: mcp::Client client(client_transport, io_ctx.get_executor());
   :end-before: std::cout << "Client: Calling request_user_info tool\n";
   :dedent: 20

ElicitResult Actions
--------------------

The ``ElicitResult`` returned by the client contains an ``action`` field of type ``ElicitAction``:

- ``ElicitAction::eAccept``: The user provided the requested information or confirmed the action. For form-based elicitation, the ``content`` field will contain the submitted data.
- ``ElicitAction::eDecline``: The user explicitly refused to provide the information.
- ``ElicitAction::eCancel``: The user dismissed the request without making a choice (e.g., closed a dialog).

.. code-block:: cpp

   if (result.action == ElicitAction::eAccept) {
       // Process result.content
   } else if (result.action == ElicitAction::eDecline) {
       // Handle refusal
   } else if (result.action == ElicitAction::eCancel) {
       // Handle cancellation
   }

Example Walkthrough
-------------------

The complete elicitation flow involves:

1. **Server** calls ``ctx.elicit()`` within a tool handler.
2. **SDK** sends an ``elicitation/create`` request to the client (in a 2026-07-28 session, it answers the client's request with an ``input_required`` result instead).
3. **Client** receives the request via its ``on_elicitation()`` handler.
4. **Client** presents a UI to the user and awaits their response.
5. **Client** returns an ``ElicitResult`` to the server.
6. **Server** resumes execution with the provided data or handles the refusal.

For a full working example, see ``examples/features/elicitation.cpp``.

See Also
--------

- :doc:`context` for more on reverse RPC capabilities.
- :doc:`tools` for tool registration and handlers.
