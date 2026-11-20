# orbit

A Hyprland plugin that turns workspaces around a planet instead of sliding them.

Each workspace is a page standing on a huge planet whose centre sits far below the screen. Switching pages spins the planet: the page you leave swings away along the curve, the next one rises in from the other side. Windows stay live the whole way, so videos keep playing and terminals keep scrolling.

It was made for [ETEA Shell](https://github.com/SDcold/etea-shell), which draws the planet itself and is meant to turn it in step with the plugin.

> Proof of concept. Built and tested against Hyprland 0.57.2 only.

## Build

```sh
make
hyprctl plugin load "$PWD/orbit.so"
```

Try it in a nested session first, a crashing plugin takes the compositor down with it:

```sh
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

The turn replaces Hyprland's own `workspaces` animation while the plugin is enabled.

## Events

On socket2, for shells that want to move along:

- `orbit>>FROM,TO,STEPS,DURATION_MS` when a turn starts
- `orbitdone>>FRAMES,SECONDS` when it ends

## Shells with their own transitions

A shell that draws its own transition over a switch can ask the plugin to stay out of that one, in the same dispatch:

```sh
hyprctl dispatch '(function() hl.plugin.orbit.still() return hl.dsp.focus({ workspace = 3 }) end)()'
```

## How it works

On a workspace change the plugin lets Hyprland switch at once, then for every frame of the turn it renders the windows of both pages into their own framebuffers (the same path Hyprland uses for workspace capture, with the screen's own blur so see-through windows keep their glass) and lays them back down rotated around the pivot. Layers are left alone: wallpaper and bottom layers stay put underneath, bars stay on top.
