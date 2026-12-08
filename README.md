# orbit

A Hyprland plugin that turns workspaces around a planet instead of sliding them.

![Three pages turning around ETEA's planet: a terminal scrolling code next to a clock, a video, then two pages back at once. Windows keep moving the whole way.](doc/demo.webp)

Each workspace is a page standing on a huge planet whose centre sits far below the screen. Switching pages spins the planet: the page you leave swings away along the curve, the next one rises in from the other side. Windows stay live the whole way, so videos keep playing and terminals keep scrolling, and see-through windows keep their blur.

It was made for [ETEA Shell](https://github.com/SDcold/etea-shell), which draws the planet and turns it in step with the plugin. It works on its own too, with any wallpaper.

> Early days. Built and tested against **Hyprland 0.57.2** only, on a single screen at scale 1.

## Install

With hyprpm:

```sh
hyprpm update
hyprpm add https://github.com/SDcold/orbit
hyprpm enable orbit
```

Then have it loaded at every start, in your Lua config:

```lua
hl.on("hyprland.start", function()
    hl.exec_cmd("hyprpm reload -n")
end)
```

Or build it yourself, against the headers of the Hyprland you run:

```sh
make
hyprctl plugin load "$PWD/orbit.so"
```

and load it from your config with `hl.plugin.load("/path/to/orbit.so")`.

### After a Hyprland update

Hyprland only loads a plugin built against its exact commit and the minor versions of aquamarine, hyprutils, hyprgraphics, hyprcursor and hyprlang. A rebuilt package, or a new hyprgraphics alone, is enough for it to refuse orbit. With hyprpm, `hyprpm update` takes care of it. With your own build on Arch, a pacman hook can rebuild it for you:

```sh
contrib/install-pacman-hook.sh            # asks for sudo once
contrib/install-pacman-hook.sh --remove   # takes it away
```

After each update of one of those packages, pacman runs `contrib/rebuild.sh` as you (never as root). The running Hyprland keeps the plugin it already loaded, and the new build loads at its next start. If the build fails, the error is left in `build.log`.

## Try it first

A plugin runs inside the compositor, so a crash takes your session down with it. Try it in a nested Hyprland first:

```sh
make
Hyprland -c test.lua   # from this folder, inside your running session
```

In there, `ALT + 1…8` switches pages, `ALT + Return` opens a terminal, `ALT + Q` closes it.

## Options

```lua
hl.config({
    plugin = {
        orbit = {
            enabled = 1,
            pages = 8,              -- pages round the planet, one step is a full turn / pages
            duration = 380,         -- ms for one page; longer jumps take a little longer
            terrain_height = 0.089, -- ground share of the screen height
            terrain_curve = 3600,   -- planet radius, for a 1600 px wide screen
            invert = 0,             -- turn the other way
        },
    },
})
```

The turn replaces Hyprland's own `workspaces` animation while the plugin is enabled. A jump of several pages turns several steps, at most half a turn, the shortest way round.

ETEA sets all of these itself, from its own planet and pace.

## For shells

Events on socket2, to move something along with the turn:

- `orbit>>FROM,TO,STEPS,DURATION_MS` when a turn starts
- `orbitdone>>FRAMES,SECONDS` when it ends

The turn eases in and out with a cubic curve, so a shell starting its own clock on `orbit` stays in step.

The plugin can also follow the fingers. Hand it a gesture's callbacks and the windows turn under them, then glide on to the next page or back once you let go (a third of the way, or a flick):

```lua
hl.gesture({ fingers = 4, direction = "horizontal", action = {
    start = function() hl.plugin.orbit.swipe("start") end,
    update = function(e) hl.plugin.orbit.swipe("move", e.delta.x) end,
    finish = function(e) hl.plugin.orbit.swipe("end", e.cancelled == true) end,
} })
```

Shells hear about it as `orbitswipe>>FROM,TO,STEPS` when the way is picked, `orbitmove>>PROGRESS` under the fingers, `orbitglide>>COMMIT,MS` on letting go, then `orbitdone`. `swipe = 0` turns it off, and `last_page` caps how far it goes.

A shell that draws its own transition over a switch can ask the plugin to stay out of that one, in the same dispatch:

```sh
hyprctl dispatch '(function() hl.plugin.orbit.still() return hl.dsp.focus({ workspace = 3 }) end)()'
```

## How it works

On a workspace change the plugin lets Hyprland switch at once. Then, for every frame of the turn, it renders the windows of both pages into their own framebuffers (the path Hyprland uses for workspace capture, with the screen's own blur so see-through windows keep their glass) and lays them back down rotated around the pivot. Layers are left alone: the wallpaper and bottom layers stay underneath, bars stay on top.

## Not there yet

- Only tested on one screen, at scale 1. HiDPI and several screens should work but haven't been tried.
- Switching again mid-turn starts the new turn from rest instead of carrying on.
- Hyprland's own `workspace` gesture isn't turned, it still slides: use the `swipe` callbacks above.
- The blur inside see-through windows turns with the page, not with the world behind it.

## License

GPL-3.0, like ETEA Shell.
