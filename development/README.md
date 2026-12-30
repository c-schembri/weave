# Development Infrastructure

Shared tools for building and testing Weave. None of this is installed.

| Folder | Contents |
| --- | --- |
| [build/](build/) | Shared CMake rules |
| [packaging/](packaging/) | Install support and tests that use an installed copy |
| [testing/](testing/README.md) | Cross-module tests and shared fixtures |
| [benchmarks/](benchmarks/README.md) | Shared benchmark tools |

Code, tests and tools for a single feature belong in `modules/<feature>/`.
