RPCS3
=====

[![GitHub Actions](https://img.shields.io/github/actions/workflow/status/RPCS3/rpcs3/rpcs3.yml?branch=master&logo=github&label=Actions)](https://github.com/RPCS3/rpcs3/actions/workflows/rpcs3.yml)
[![RPCS3 Discord Server](https://img.shields.io/discord/272035812277878785?color=5865F2&label=RPCS3%20Discord&logo=discord&logoColor=white)](https://discord.gg/rpcs3)

The world's first free and open-source PlayStation 3 emulator/debugger, written in C++ for Windows, Linux, macOS and FreeBSD.

## What this fork adds

This is an experimental fork of RPCS3. It carries work that is not in upstream yet. It is for testing, not for daily use.

- **A new Metal 4 renderer for Apple Silicon Macs.** It drives the GPU in a newer, lower-level way than the current Metal renderer. The goal is less memory use and fewer copies per frame on M-series chips.
- **The emulator survives GPU errors.** If the GPU drops a piece of work, the emulator now repairs what it can and keeps running. Before, the game could wait forever on that work.
- **Safer memory handling on the CPU side.** Guest memory is protected one 4 KB page at a time, so a bad access is caught and handled instead of crashing the app.
- **Caches rebuild when they should.** Shaders and translated game code get new cache files when the code that generates them changes, so an update does not leave you with stale results.

Everything else is upstream RPCS3.

**Please open all issues in this fork, not upstream.** The RPCS3 team does not maintain these changes, so a report posted there costs them time and cannot be fixed by them. Do not open issues, pull requests or support threads in the upstream RPCS3 GitHub or Discord about this fork, and do not ping their developers about it. Use this repository's issue tracker instead. If a problem also happens in an upstream build, say so in your issue here and we will forward it the right way if it is useful to them.

## Releases

Releases of this fork are landmarks, not stable builds. Each one is a tag on the `release/metal4` branch, named with a semantic version: `v0.1.0`, `v0.2.0`, and so on. A version increase means "another point on the Metal 4 line", not "safe to depend on".

Pushing such a tag publishes a macOS build on the Releases page automatically. Every release is built from the scrubbed release branch and carries the commit it came from. Download the newest tag unless a specific issue says otherwise.

You can find some basic information on our [**website**](https://rpcs3.net/). Game info is being populated on the [**Wiki**](https://wiki.rpcs3.net/).

The forums and Discord linked above belong to the upstream RPCS3 project and are for upstream RPCS3. This fork has no channel there: use this repository's Issues to ask about it, report a problem in it, or send a change to it. That keeps the upstream team's time for their own project.

[**Support the Lead Developers on Patreon**](https://rpcs3.net/patreon)

## Contributing

If you want to help the project but do not code, the best way to help out is to test games and make bug reports. See:
* [Quickstart](https://rpcs3.net/quickstart)

If you want to contribute as a developer, please take a look at the following pages:

* [Coding Style](https://github.com/RPCS3/rpcs3/wiki/Coding-Style)
* [Developer Information](https://github.com/RPCS3/rpcs3/wiki/Developer-Information)

**Before opening a pull request, please read our [contribution guidelines](.github/CONTRIBUTING.md).** In short:

* The upstream contribution rules below are copied from RPCS3 and apply to changes offered upstream. Changes to this fork go through this repository's Issues and pull requests only; do not discuss them in upstream RPCS3 channels.
* Pull requests from first-time contributors must link an issue that a maintainer has assigned to them (`Fixes #<issue number>` in the description). Pull requests without one are closed automatically.
* Test your changes before submitting them. AI-assisted contributions must be disclosed, and you must fully understand and own any code you submit. See the [AI use policy](.github/CONTRIBUTING.md#ai-use).

## Building

See [BUILDING.md](BUILDING.md) for more information about how to setup an environment to build RPCS3.

## Running

Check our friendly [quickstart](https://rpcs3.net/quickstart) guide to make sure your computer meets the minimum system requirements to run RPCS3.

Don't forget to have your graphics driver up to date and to install the [Visual C++ Redistributable Packages for Visual Studio 2022](https://aka.ms/vs/17/release/VC_redist.x64.exe) if you are a Windows user.

## License

Most files are licensed under the terms of GNU GPL-2.0-only License; see LICENSE file for details. Some files may be licensed differently; check appropriate file headers for details.
