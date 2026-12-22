Use the SDK with CMake
======================

An installed SDK is found with ``find_package``:

.. code-block:: cmake

   find_package(mcp-cpp-sdk 0.5.0 EXACT CONFIG REQUIRED)
   target_link_libraries(my_application PRIVATE mcp::sdk)

The package exports these targets:

``mcp::sdk``
   The shared library.  ``find_package(mcp-cpp-sdk CONFIG REQUIRED COMPONENTS
   static)`` makes it the static library.

``mcp::sdk_shared``
   The shared library.

``mcp::sdk_static``
   The static library, where it is installed.  A program linked to it must be
   relinked when the SDK is updated.

``mcp::c_shared`` and ``mcp::c_static``
   The same libraries for programs that use the C API (``mcp/c/mcp.h``): C
   programs, and C++ programs of any standard.  They pass neither C++20 nor the
   dependencies' include paths to the program, though ``find_package`` still
   needs the dependencies installed.  ``mcp::c_static`` also links the C++
   runtime, which a C compiler leaves out.

Link these targets rather than a library file name.

pkg-config
----------

The packages also install pkg-config files: ``mcp-cpp-sdk`` (the shared
library), ``mcp-cpp-sdk-shared`` and ``mcp-cpp-sdk-static``.  ``pkg-config --libs
mcp-cpp-sdk-static`` links the static SDK against the system's shared OpenSSL.
``--static`` adds OpenSSL's own static dependencies, which on Fedora, Enterprise
Linux, Debian 13 and Ubuntu 26.04 include libraries (zlib, zstd) that the
OpenSSL development package does not install.  ``mcp-cpp-sdk-static`` also
names the C++ runtime (``-lstdc++ -lm`` with GCC), so a C compiler can link the
static SDK.
