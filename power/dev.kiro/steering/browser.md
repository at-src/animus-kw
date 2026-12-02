# The browser build and the hand-over

`animus build <id> --target web` compiles with Emscripten and stages the page in
`work/<id>/build/web/`: `index.html`, `page.js`, `audio-worklet.js`, `config.json` and
`animus.mjs` / `animus.wasm`. The staged folder holds no game files.

The page asks the player for their game folder, copies it into the browser's private
storage once, and starts the game on a worker. Sound starts on the first click or key.

## Checking it

`tools/animus/browser_check.mjs` drives headless Chromium: it opens the page, lets it load
the game from the same origin (`files_url` in `config.json`, for a copy the user serves to
themselves), plays, and saves a screenshot. Use it before telling the user it is ready.

## Hand-over

Tell the user:

- the command: `animus serve <id>`, then open `http://127.0.0.1:8080/`;
- which browsers work: current Chrome and Edge;
- the controls the game uses, and Alt+Enter for full screen;
- that a hosted copy contains their game's files once loaded, so it is for them and
  people who own the game.
