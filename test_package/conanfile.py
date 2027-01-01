import os

from conan import ConanFile
from conan.tools.build import can_run
from conan.tools.cmake import CMake, CMakeDeps, CMakeToolchain, cmake_layout


class McpCppSdkTestPackage(ConanFile):
    settings = "os", "compiler", "build_type", "arch"
    test_type = "explicit"

    def requirements(self):
        self.requires(self.tested_reference_str)

    def layout(self):
        cmake_layout(self)

    def generate(self):
        CMakeDeps(self).generate()
        toolchain = CMakeToolchain(self)
        # find_package() asks for exactly the version under test.
        toolchain.cache_variables["MCP_CPP_SDK_EXPECTED_VERSION"] = str(
            self.dependencies["mcp-cpp-sdk"].ref.version
        )
        toolchain.generate()

    def build(self):
        cmake = CMake(self)
        cmake.configure()
        cmake.build()

    def test(self):
        if can_run(self):
            for program in ("mcp-cpp-sdk-test-package", "mcp-cpp-sdk-test-package-c"):
                self.run(os.path.join(self.cpp.build.bindirs[0], program), env="conanrun")
