-- Nested test session for the orbit plugin
hl.monitor({ output = "", mode = "preferred", position = "auto", scale = 1 })
hl.plugin.load(os.getenv("PWD") .. "/orbit.so")
hl.config({
    misc = { disable_hyprland_logo = true, disable_splash_rendering = true, background_color = 0xff1d2a3a },
    general = { gaps_out = 24, gaps_in = 12, border_size = 3 },
    decoration = { rounding = 14 },
    plugin = { orbit = { pages = 8, duration = 380 } },
})
