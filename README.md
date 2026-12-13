# sshf

![sshf shows an underlined ls -l before the remote echo, then displays the file listing](docs/sshf-demo.gif)

sshf (SSH fast) is an extensive C++23 wrapper around OpenSSH primarily used for interactive shells. On slow or unstable connections, it can show shell edits locally whilst it waits for the remote shell to echo them back. These edits stay underlined until confirmed and trails the confirmed inputs. If the echo differs, sshf will automatically roll back the rendering.

For edits, sshf targets a **key-to-paint time < 16.67 ms**, which is 
one refresh interval at 60 Hz (on a standard screen). The idea being that a human operator cannot perceive the difference in the lag which is used as a basis for the benchmark. 

It has a few tricks like using dirty cells and ranges to be able to repaint only the delta of the emulated terminal and prioritises local edits over remote output whilst deliberately reconciling data before an enter key is pressed whilst preserving input order.

## Install

### Release packages

On Ubuntu 24.04, download the `.deb` for your architecture (`amd64` or `arm64`) from GitHub Releases and install it with `apt`. Run the command from the download directory with just the package you want to install.

```sh
sudo apt install ./sshf_*.deb
```

On macOS 15 or later (Apple Silicon), download the `arm64` archive. There's no Intel macOS package — it isn't built or maintained. The release binary includes libvterm and uses the OpenSSH client on your Mac.

```sh
mkdir -p ~/.local/bin ~/sshf-release
tar -xzf sshf-*-macos-*.tar.gz -C ~/sshf-release --strip-components=1
install -m 755 ~/sshf-release/bin/sshf ~/.local/bin/sshf
~/.local/bin/sshf --help
```

### Build from source

**sshf targets macOS (Apple Silicon) and Linux, tested on Ubuntu 24.04.** 

To build it, you'll need a C++23 compiler, CMake 3.24 or later, Ninja, pkg-config and libvterm 0.3.3 or later. You'll need OpenSSH to run it.

**macOS** with Xcode Command Line Tools and Homebrew ([libvterm package](https://formulae.brew.sh/formula/libvterm))

```sh
brew install cmake ninja pkgconf libvterm
```

**Ubuntu 24.04 or later** ([libvterm package](https://packages.ubuntu.com/search?keywords=libvterm-dev))

Enable the Universe repository if `apt` can't find `libvterm-dev`.

```sh
sudo apt install build-essential cmake ninja-build pkg-config libvterm-dev openssh-client
```

**Fedora** ([libvterm package](https://packages.fedoraproject.org/pkgs/libvterm/libvterm-devel/))

```sh
sudo dnf install gcc-c++ cmake ninja-build pkgconf-pkg-config libvterm-devel openssh-clients
```

From the repository root, build and run the executable.

```sh
cmake --preset release
cmake --build --preset release
./build/release/sshf --help
```

The **Build release packages** workflow builds and checks the packages on GitHub Actions. Download its artifacts and attach the `.deb` and `.tar.gz` files when you create a release.

## Usage

```sh
sshf user@host.example.com
sshf -J bastion.example.com user@host.example.com
sshf --native user@host.example.com
sshf -F ~/.ssh/work.conf user@host.example.com
```

Run `./build/release/sshf` if the executable is outside your `PATH`. Put `--native` before SSH arguments to pass terminal bytes through directly. Optimistic rendering is on by default in interactive sessions.

## Configuration

sshf reads your usual OpenSSH configuration through `ssh` and passes through all the arguments as usual e.g. `-J` or `-i`. To use a host alias such as `sshf uat`, add an entry to `~/.ssh/config`.

```sshconfig
Host uat
    HostName host.example.com
    User myuser
    ProxyJump bastion.example.com
```

The latency readout shows `Keystroke RTT -- ms` until the first confirmed edit, then keeps the latest edit-to-RTT timing visible. It refreshes at most once per second when new samples arrive. It has an adaptive feature where the confirmation window will lengthen up to 8s for reconciling changes.

`Ctrl+C` is sshf's only keyboard cancel shortcut and will cancel everything. It cancels a held Enter or an incomplete key sequence and sends the interrupt to SSH.

Paste status shows capture and write progress. `Written to Terminal` means the local PTY accepted all paste bytes. `Waiting for remote` means that it is waiting for remote for output. Later keystrokes wait behind the paste. Furthermore, it stages a paste before sending it. This lets it reject an invalid paste or one over the 4 MiB payload limit without leaving partial input on the remote command line. In contrast, OpenSSH starts streaming as bytes arrive. Staging delays the first byte and uses local memory, and a disconnect after transmission starts can still leave partial input on the remote side. The motivation here is that a 4MiB payload is massive and should not be reached as this project is spawned from human operators typing interactive shell commands in unstable local/remote network connections.

If the paste (or anything else) ever gets stuck, then press `Ctrl+c` will do the trick. sshf drops the unfinished pastes, sends an interrupt to the underlying SSH and normal keystrokes can resume.

## Tests

```sh
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

The [terminal tests](tests/terminal.cpp) cover editing and rendering. The [transport tests](tests/transport.cpp) cover ordering and backpressure. With Python 3 available, CTest also runs the [session tests](tests/session_pty.py) with local PTYs and a simulated SSH process.

## Benchmarks

In local PTY tests with simulated SSH, all 200 edits painted within the 16.67 ms target. Timings exclude the network and display.

| Workload | Median | P95 | P99 | Maximum |
|---|---:|---:|---:|---:|
| Keystroke → local paint at 10 keys/s, 20 ms | 0.14 ms | 0.31 ms | 0.33 ms | 0.34 ms |
| Keystroke → local paint at 20 keys/s, various 100–400 ms | 0.14 ms | 0.28 ms | 0.34 ms | 0.35 ms |
| Keystroke → SSH peer during a 256 KiB output burst | 0.99 ms | 1.27 ms | 1.31 ms | 1.33 ms |
| First keystroke after the prompt appears → local paint | 0.01 ms | 0.02 ms | 0.03 ms | 0.24 ms |

Build the release executable and run `python3 tests/interactive_latency.py build/release/sshf`. It measures key-to-paint latency through local PTYs at a marked prompt. It sends 10 keys per second with a 20 ms simulated echo delay and reports the median, P95, P99 and maximum.

For an optional latency check, run `python3 tests/ssh_latency.py build/release/sshf` on a host with Bash and a local OpenSSH server binary at `/usr/sbin/sshd`. It uses temporary SSH keys and adds a 250 ms delay to server output.

It has a few more benchmarks during testing which advised the current data structures and features i.e. chunk size, queue channel size (spsc buffer) to be able to get at least a p95 <= 16.67ms. There's also a key decision in that we prioritise local input with a timeout of remote data read off the queue to < 2ms so that local input has a chance to be read by the main event loop and to be somewhat fairly scheduled.

There's also the issue of backpressure (for example from a long running tcpdump) however that is propagated back to the local kernel PTY and up the chain to the remote's own kernel PTY if both the sshf reader's own chunk size is 4096KB and the queue of 256KB is full. Input publishing backpressure never occurs because of the 4MB limit and that is preallocated in memory.  

## Architecture Diagram

sshf sits between the SSH Client and the local PTY and acts as an intermediary to paint the resulting screen to the local PTY after encoding and decoding.

```text
┌───────────────────────────────────────────────────────┐
│                    Local terminal                     │
└───────────────────────────────────────────────────────┘
    Keystrokes and paste           Screen updates
              ↓                           ↑
┌───────────────────────────────────────────────────────┐
│                  sshf event thread                    │
├───────────────────────────┬───────────────────────────┤
│      Input handling       │       ScreenPainter       │
│       PendingInput        │  TerminalModel + overlay  │
└───────────────────────────┴───────────────────────────┘
              ↓                           ↑
┌───────────────────────────┬───────────────────────────┐
│      Outgoing queue       │      Incoming queue       │
└───────────────────────────┴───────────────────────────┘
              ↓                           ↑
┌───────────────────────────┬───────────────────────────┐
│       Writer thread       │       Reader thread       │
└───────────────────────────┴───────────────────────────┘
              ↓                           ↑
┌───────────────────────────────────────────────────────┐
│                       Local PTY                       │
└───────────────────────────────────────────────────────┘
              ↓                           ↑
┌───────────────────────────────────────────────────────┐
│                        OpenSSH                        │
└───────────────────────────────────────────────────────┘
              ↓       SSH connection      ↑
┌───────────────────────────────────────────────────────┐
│                     Remote shell                      │
└───────────────────────────────────────────────────────┘
```

## Features / Nice To Haves

- Keystrokes inside of programs (like vim) also be able to be rendered not only in the terminal but this will be a larger project
