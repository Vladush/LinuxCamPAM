# Contributing to LinuxCamPAM

Thanks for your interest in contributing! This started as a personal project for my family, and I'm happy to see it grow.

## How Can I Contribute?

### Reporting Bugs

- **Ensure the bug was not already reported** by searching on GitHub under [Issues](https://github.com/Vladush/LinuxCamPAM/issues).
- If you're unable to find an open issue addressing the problem, [open a new one](https://github.com/Vladush/LinuxCamPAM/issues/new).
- Be precise: **Include specific error logs**, your **OS version**, **camera model**, and whether you are using **IR or RGB**.

### Suggesting Enhancements

- Open a new issue with a clear title and detailed description.
- Explain *why* this enhancement would be useful to most users.

### Pull Requests

1. **Fork the repo** and create your branch from `main`.
2. If you've added code that should be tested, add tests.
3. If you've changed APIs, update the documentation.
4. Ensure the test suite passes (`make test` or `ctest`).
5. **Format your code**. We follow standard C++ conventions. If possible, run `clang-format` on your changes.

## Development Setup

See the [Main README](README.md) for full installation instructions.

### Quick Build for Devs

```bash
# 1. Build Static Dependencies (Required once)
./scripts/build_opencv.sh

# 2. Build Project
mkdir build && cd build
cmake .. -DENABLE_TESTING=ON
make
# Run tests
./linuxcampam_tests
```

### Git pre-push hook

The hook in `scripts/hooks/pre-push` stops a direct push to `master`. CMake does not install it by default. To install it into your checkout, run:

```bash
cmake -B build -DINSTALL_GIT_HOOKS=ON
```

CMake never replaces a hook that differs from this one. It prints a warning instead. Merge the two by hand, or remove your hook and configure again. Nothing is installed when `core.hooksPath` is set.

### System Architecture

Before diving into the code, we recommend reading the **[Architecture Documentation](docs/ARCHITECTURE.md)**. It contains diagrams showing how the PAM module, Daemon, and AI Engine interact, along with a "Source Code Map" to help you navigate the files.

## CI action pins

The workflows name each action by its full commit SHA. The comment after the SHA names the tag. Dependabot opens a pull request when an action has a new version (see `.github/dependabot.yml`). Pin a new action the same way. This command shows the SHA of a tag:

```bash
gh api repos/<owner>/<repo>/git/ref/tags/<tag>
```

If the answer has the type `tag`, run `gh api repos/<owner>/<repo>/git/tags/<sha>` and use the commit SHA from that answer. Container images in the workflows are pinned by SHA-256 digest (`<image>:<tag>@sha256:<digest>`).

## Security

If you discover a potential security, privacy, or data handling issue, please refer to our [Security Policy](SECURITY.md).
