# Goals

A goal is `profiles/<id>/goals/<name>.toml`:

```toml
seconds = 60                 # stop after this much guest time
frames = 0                   # or after this many presented frames
input = "menu.input"         # scripted input, in the same folder
shots = [100, 300]           # save these frames as screenshots
expect = ["first-frame", "ddraw:display_mode"]   # log events (kind or kind:key) that must all appear
```

The default goals are `entry` (the program starts), `window` (a window is created) and
`first-frame` (a frame is presented). Add goals as the game progresses:

1. `menu`: the main menu is shown. Look at the screenshot to confirm it.
2. `session`: a game session starts (a match, a map, a level), reached by scripted input.
3. `play`: the session runs for a while with input and sound (`audio=` writes a WAV).

## Input scripts

One event per line, by frame number:

```
120 click 320 240          # click at (320, 240)
150 click 320 240 right
200 tap 0x0d               # press and release Enter (a virtual-key code)
210 key 0x26 down          # hold the up arrow
260 key 0x26 up
300 move 100 100
```

Find click positions from screenshots of the previous run. Frame numbers count presented
frames, so a script stays valid when the game runs faster or slower.

Always look at the screenshots yourself before marking a visual goal as reached.
