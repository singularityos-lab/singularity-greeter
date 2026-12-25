# Singularity Greeter

> [!IMPORTANT]
> Report bugs and request features in the
> [Singularity Desktop tracker](https://github.com/singularityos-lab/singularity-desktop/issues/new/choose).

The login screen of the Singularity Desktop. It is written in C, talks to greetd
and draws with [singularity-loginui](https://github.com/singularityos-lab/singularity-loginui).

## Requirements

- [Meson](https://mesonbuild.com/) >= 0.59
- wayland-client and wayland-scanner
- xkbcommon
- GLib and GIO
- json-glib
- fontconfig
- `sinty-system-1`, the system library of [libsingularity](https://github.com/singularityos-lab/libsingularity)
- [singularity-loginui](https://github.com/singularityos-lab/singularity-loginui)
- [greetd](https://git.sr.ht/~kennylevinsen/greetd) at runtime
- accountsservice at runtime, for the accent color, wallpaper and avatar of each user

## Build & Install

```sh
meson setup build
meson compile -C build
meson install -C build
```

## Preview

Show the interface without a greetd socket:

```sh
singularity-greeter --preview
```

## License

GPL-3.0-only - see [LICENSE](LICENSE).

## Use of Generative AI

Maintainers may use generative AI tools as assistants while working on singularity-greeter. Non-trivial assisted commits disclose the tool, model, and scope of the work.

AI tools may assist with code comments, documentation, repetitive code, and issue triage. Maintainers make project decisions and review every assisted change before it is merged.

Use these trailers for non-trivial assisted commits:

```plain
Assisted-by: <tool>:<model-version>
AI-Scope: <what the tool generated and the prompt or a short prompt summary>
```

Single-line completions, renames, and formatting changes do not need trailers.

Coding agents must also follow [AGENTS.md](AGENTS.md) before changing files,
creating commits, or opening pull requests.
