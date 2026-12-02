---
name: browser-build
description: Reference for the Animus browser build - the Emscripten target, the worker and page split, cross-origin isolation, the private file system for game files, frames, input and the audio worklet, and how to check a build in headless Chromium. Use when changing host/web.c, host/web/, tools/animus/web.py or browser_check.mjs, or when a browser build fails while the native one works.
---

# The browser build

## Building

- `animus build <id> --target web` compiles the translation and the engine with Emscripten and stages the page in `work/<id>/build/web/`: `index.html`, `page.js`, `audio-worklet.js`, `config.json` and the `animus` JavaScript and WebAssembly files. No game files go there.
- The link uses threads (`-pthread`, a pthread pool), `PROXY_TO_PTHREAD` so the game's main thread is a worker, a growable heap up to 4 GB, and a modularized ES module for the web and worker environments.
- `--target node` builds the same engine with the headless host for Node, which runs the same test programs without a browser.

## Page and worker

- The engine runs on a worker. `host/web.c` hands each finished frame to the page's main thread, which draws it on the `screen` canvas. If the page is still drawing the previous frame, the new one is dropped, so a slow page never stalls the game.
- Keyboard and mouse events on the page are forwarded into the shared input state the Windows layer reads.
- Sound: the engine mixes 44.1 kHz stereo floats into a ring in shared memory; `audio-worklet.js` plays from it. Browsers start audio only after a user gesture, so sound starts on the first click or key.

## Game files

- The page asks the player for their installed game folder (`showDirectoryPicker`) and copies it once into the origin's private file system (OPFS). The engine mounts it at `/opfs`.
- `config.json` carries the executable name, the guest install path, the disc label and the profile's registry values.
- For a copy the player serves to themselves, `config.files_url` names a same-origin file list; `?autoload` loads from it. The browser check uses this.

## Cross-origin isolation

Shared memory needs it. `animus serve <id>` serves the staged folder on `127.0.0.1:8080` with `Cross-Origin-Opener-Policy: same-origin`, `Cross-Origin-Embedder-Policy: require-corp` and `Cross-Origin-Resource-Policy: same-origin`. Without them the page stops with a message saying so. Any other server must send the same headers.

## Checking a build

```
node tools/animus/browser_check.mjs <url> <screenshot.png> <seconds> [chromium executable]
```

It opens the page in headless Chromium, lets it load the game from the same origin, waits until the canvas has lit pixels, saves a screenshot and prints the page's console. `tests/test_browser.py` runs it on a GDI test program; it needs Emscripten, Node with `playwright-core` (`animus setup`) and a Chromium (`ANIMUS_CHROMIUM`), and skips without them.

## When the browser build fails but native works

1. Read the console lines the check printed: a `pageerror`, an abort message or a missing file.
2. Check isolation: `crossOriginIsolated` must be true.
3. Run the Node build of the same profile: if it fails too, the problem is in the engine under Emscripten (threads, file system, memory size), not the page.
4. Compare file paths: the game folder is under `/opfs`, and case-insensitive lookup must find the files there.
