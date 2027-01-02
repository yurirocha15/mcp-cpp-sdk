# Roadmap

This repository is an independent community SDK. The work below makes the project
ready for Tier 1 of the
[SDK tier requirements](https://modelcontextprotocol.io/community/sdk-tiers).
Only MCP governance assigns official tiers, so the project reports measured
conformance and never claims a tier.

The [specification support](https://mcp-cpp-sdk.yurirocha.com/spec-support.html)
page lists what the SDK implements today, and the [changelog](CHANGELOG.md) lists
what each release added.

## Where the SDK stands

- Every scenario that CI runs with the pinned conformance runner passes, for
  servers and clients of protocol revision 2025-11-25, with no expected failures.
- Every scenario that the requirement sets of 2026-07-28 and 2025-11-25 score
  passes with the alpha conformance runner, and a new failure blocks merges.
- Releases are project-stable `0.x` versions. The tier rules ask for `1.0.0` or
  later.

## Work items

| Work item | State |
|---|---|
| DPoP (SEP-1932), a protocol extension that no tier requires | In progress |
| Workload identity federation | Waits until its extension specification is merged |
| The Tier 1 response times: triage within two business days and a fix for `P0` issues within seven days | Planned |

## Stable 1.0 release

- Freeze the supported C++ API, compatibility policy, compiler matrix, and
  dependency floors.
- Complete the public API and dependency review, including the token validator
  types: `auth::TokenValidator` answers `bool`, while the HTTP transports'
  validators answer `TokenValidation`.
- Publish a non-prerelease `1.0.0` with migration notes and immutable
  conformance evidence, measured against the protocol revision and the
  conformance runner that are current at that time.

## Tier 1 readiness

- Maintain 100% of applicable client and server conformance for the accepted
  current protocol revision.
- Track MCP release candidates early enough to support required features on the
  release schedule agreed with the SDK Working Group.
- Maintain explicit source, ABI, deprecation, dependency, and breaking-change
  policies for every stable release.
