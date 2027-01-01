#include <mcp/c/mcp.h>

#include <stdlib.h>

int main(void) { return mcp_version()[0] != '\0' ? EXIT_SUCCESS : EXIT_FAILURE; }
