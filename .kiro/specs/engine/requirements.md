# Requirements Document

## Introduction

Animus ports old 32-bit Windows games to the web browser. The engine translates a game's x86 executable into C ahead of time, compiles that C to WebAssembly, and links it against a reimplementation of the Windows and DirectX interfaces the game calls. The game's own code runs unchanged on top of that layer. No CPU emulator runs at play time.

The engine is general: nothing in the engine names a specific game. Everything that is specific to one game lives in that game's profile. Each user supplies their own copy of a game. The engine starts with the Windows and DirectX base every game needs; what a particular game needs beyond that is added by the porting agent while it ports the game.

## Glossary

- **Guest**: the original game executable and the code translated from it.
- **Host**: the Animus runtime the guest runs on (native for tests, WebAssembly in the browser).
- **Image**: the guest executable mapped into guest memory at its preferred base.
- **Import**: a Windows function the guest calls through its import table.
- **Profile**: the per-game configuration (identity, hashes, registry values, files, patches).
- **Translation**: the C code generated from the guest's machine code.

## Requirements

### Requirement 1: Survey an executable

**User Story:** As a game owner, I want to know quickly whether my game can be ported, so that I don't spend time on one that can't.

#### Acceptance Criteria

1. WHEN the user points the survey at a folder or an executable, THE survey SHALL report, for every PE file found, its architecture, image base, entry point and section list.
2. THE survey SHALL list every imported DLL and function, and mark which ones the host already implements.
3. THE survey SHALL identify the graphics API the executable uses (DirectDraw, Direct3D versions 3 to 9, OpenGL, or none).
4. IF the executable is 64-bit, packed, or its code is encrypted or checked at run time by copy protection or DRM, THEN THE survey SHALL report a STOP verdict and the reason.
5. THE survey SHALL report a GO, HARD or STOP verdict for every executable.
6. THE survey SHALL run without network access and without modifying any game file.
7. WHEN an executable carries protection markers but its code is readable as supplied, THE survey SHALL report the markers and SHALL NOT stop on them.

### Requirement 2: Analyse the executable

**User Story:** As the engine, I need a complete list of the guest's functions, so that every reachable instruction is translated.

#### Acceptance Criteria

1. THE analyser SHALL discover functions by recursive descent from the entry point, the export table, relocated pointers into code sections, and call targets.
2. THE analyser SHALL recover jump tables used by indirect jumps inside a function.
3. THE analyser SHALL record, for each function, its address, its instructions and its basic blocks.
4. THE analyser SHALL write its results to a single JSON file that the translator reads.
5. WHEN the analyser cannot decode bytes at a reachable address, THE analyser SHALL report the address and continue with the rest of the image.
6. THE analyser SHALL accept extra function entry points from the profile.

### Requirement 3: Translate x86 to C

**User Story:** As the engine, I need each guest function turned into equivalent C, so that it can be compiled for any host.

#### Acceptance Criteria

1. THE translator SHALL emit one C function per guest function.
2. THE translated code SHALL keep guest registers, flags and the x87 stack in a CPU state structure, and SHALL keep the guest stack in guest memory.
3. THE translator SHALL support the integer, string, x87 and control-flow instructions the target games use, and SHALL compute EFLAGS with the results the x86 architecture defines.
4. WHEN the guest makes an indirect call or jump, THE translated code SHALL resolve the target through a dispatch table from guest addresses to translated functions.
5. IF a dispatch target is not in the table, THEN THE runtime SHALL stop with the target address and the caller's address.
6. IF the translator meets an instruction it does not support, THEN THE translated code SHALL stop at run time with the instruction's address and mnemonic when it is reached.
7. THE translation of a function SHALL be deterministic: the same input produces the same C.
8. THE test suite SHALL compare translated instructions against reference x86 results for registers, flags and memory.

### Requirement 4: Runtime

**User Story:** As translated code, I need memory, a loaded image and a way to call the host, so that the guest program can start and run.

#### Acceptance Criteria

1. THE runtime SHALL provide a flat 32-bit guest address space and map the image's sections at their virtual addresses.
2. THE runtime SHALL apply base relocations WHEN the image cannot load at its preferred base.
3. THE runtime SHALL bind every import to a host implementation, or to a stub that stops with the DLL and function name when called.
4. THE runtime SHALL provide a guest heap, thread-local storage, and guest threads.
5. THE runtime SHALL support structured exception frames to the extent the target games use them.
6. WHEN the guest crashes, THE runtime SHALL report the faulting address, the registers and the guest return addresses on the stack.

### Requirement 5: Windows layer

**User Story:** As the guest, I need the Windows functions I call to behave like Windows, so that I run without Windows.

#### Acceptance Criteria

1. THE Windows layer SHALL implement the kernel32, user32, gdi32, advapi32, winmm and ole32 functions the target games call.
2. THE Windows layer SHALL map guest file paths onto the game folder case-insensitively and SHALL keep writes in a separate save area.
3. THE Windows layer SHALL serve registry values from the profile.
4. THE Windows layer SHALL provide window messages, timers and the system clock.
5. THE Windows layer SHALL log every import's first call WHEN logging is enabled.

### Requirement 6: DirectDraw

**User Story:** As a 2D game, I need DirectDraw surfaces, palettes and blits, so that I can draw my picture.

#### Acceptance Criteria

1. THE DirectDraw layer SHALL implement IDirectDraw, IDirectDrawSurface, IDirectDrawPalette and IDirectDrawClipper at the interface versions the target games request.
2. THE DirectDraw layer SHALL support 8-bit palettized and 16-bit surfaces, locking, blits with colour keys, and flips.
3. THE DirectDraw layer SHALL support GDI drawing, including text, onto surfaces through GetDC.
4. THE DirectDraw layer SHALL present the primary surface to the host display once per frame.

### Requirement 7: Direct3D 8

**User Story:** As a 3D game, I need Direct3D 8, so that I can render my scenes.

#### Acceptance Criteria

1. THE Direct3D 8 layer SHALL implement IDirect3D8, IDirect3DDevice8 and the resource interfaces the target games call.
2. THE Direct3D 8 layer SHALL render through WebGPU in the browser.
3. THE Direct3D 8 layer SHALL support vertex buffers, index buffers, textures (including DXT formats), render states, texture stage states, and vertex and pixel shaders at versions 1.x.
4. IF a game uses a Direct3D feature the layer does not implement, THEN THE layer SHALL log the feature by name.

### Requirement 8: Sound and input

**User Story:** As a player, I want to hear the game and control it with keyboard, mouse and gamepad.

#### Acceptance Criteria

1. THE DirectSound layer SHALL mix the guest's sound buffers and play them through Web Audio in the browser.
2. THE DirectInput layer and window messages SHALL deliver keyboard, mouse and gamepad input.
3. Audio SHALL start on the player's first interaction, as browsers require.

### Requirement 9: Browser host

**User Story:** As a player, I want to open a page and play my own copy of the game.

#### Acceptance Criteria

1. THE page SHALL let the player pick their own game folder, and SHALL store it in the browser's private storage (OPFS) without uploading it.
2. THE page SHALL start the game on a worker thread and draw it on a canvas.
3. THE local server SHALL send the cross-origin isolation headers that WebAssembly threads need.
4. THE build output and the repository SHALL contain no game files and no code generated from a game.

### Requirement 10: Headless test host

**User Story:** As the porting agent, I need to run a game without a browser, drive it and look at the result, so that I can check progress myself.

#### Acceptance Criteria

1. THE headless host SHALL run the same translation as the browser build.
2. THE headless host SHALL accept scripted input by frame number.
3. THE headless host SHALL save screenshots at requested frames.
4. THE headless host SHALL write a machine-readable log of imports called, unimplemented calls, dispatch misses and crashes.
5. THE headless host SHALL stop after a requested number of frames or seconds.

### Requirement 11: Ownership and protection

**User Story:** As the project, we only work with games people own, and never break copy protection.

#### Acceptance Criteria

1. THE engine SHALL never download game files.
2. THE engine SHALL refuse to translate an executable that the survey marks as protected.
3. THE engine SHALL keep game files, analysis results, translations and builds out of version control.
4. THE profile SHALL pin the exact executable it supports by SHA-256.

### Requirement 12: Growth through porting

**User Story:** As the project, we want the engine to grow by porting games, so that each new game makes it more capable.

#### Acceptance Criteria

1. WHEN a game needs a Windows or DirectX feature the engine lacks, THE missing feature SHALL be added to the engine as a general implementation, never as code that names the game.
2. THE engine SHALL support one 2D game using DirectDraw and one 3D game using Direct3D 8 from the same build, differing only in their profiles.
3. EVERY feature added during a port SHALL come with a test that does not need the game.
