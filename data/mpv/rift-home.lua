-- SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
-- SPDX-License-Identifier: Apache-2.0
--
-- Rift Home's script for mpv. Rift Home puts it in mpv's scripts folder when it starts (and writes it again when a new
-- Rift Home brings a new version). It acts only in an mpv shown in Rift Home, however that mpv was started (from Rift
-- Home, a file manager, Stremio's external player):
-- - a control socket, from which Rift Home reads the film's own scene light (HDR10+, Dolby Vision) and gives it to the
--   headset: rift-home-mpv-<Rift Home's display>-<mpv's pid>.sock in XDG_RUNTIME_DIR. An mpv that has a control socket
--   already keeps it, and Rift Home is pointed to that one;
-- - HDR described by the film's own metadata (target-colorspace-hint=yes, target-colorspace-hint-mode=source), as Rift
--   Home starts mpv itself; an option you set (mpv.conf, the command line) stays as you set it;
-- - while Rift Home shows a 3D film from it in 3D (each eye its own half of the picture), what mpv draws over the film
--   is hidden: its controls, messages and subtitles, drawn across both halves (each eye saw a part of them), and a click
--   (the trigger, or A: a right click, mpv's menu, drawn over the film too) pauses or plays. All as it was again when it
--   no longer does (script-message rift-home-3d on|off, from Rift Home).
-- Outside Rift Home it does nothing.

local display = os.getenv("WAYLAND_DISPLAY") or ""
if not display:match("^rift%-home%-%d+$") then
    return
end

for option, value in pairs({["target-colorspace-hint"] = "yes", ["target-colorspace-hint-mode"] = "source"}) do
    local current = mp.get_property(option)
    if current ~= nil and not mp.get_property_native("option-info/" .. option .. "/set-from-commandline")
        and current == mp.get_property("option-info/" .. option .. "/default-value") then
        mp.set_property(option, value)
    end
end

local before3d = nil -- the settings 3D changed, as they were
mp.register_script_message("rift-home-3d", function(state)
    local changed = {"osd-level", "osd-bar", "sub-visibility", "secondary-sub-visibility"}
    if state == "on" and before3d == nil then
        before3d = {}
        for _, property in ipairs(changed) do
            before3d[property] = mp.get_property(property)
        end
        mp.commandv("script-message", "osc-visibility", "never", "no-osd")
        mp.set_property("osd-level", "0")
        mp.set_property("osd-bar", "no")
        mp.set_property("sub-visibility", "no")
        mp.set_property("secondary-sub-visibility", "no")
        local function pause()
            mp.command("cycle pause")
        end
        mp.add_forced_key_binding("MBTN_LEFT", "rift-home-3d-click", pause)
        mp.add_forced_key_binding("MBTN_RIGHT", "rift-home-3d-right-click", pause)
    elseif state == "off" and before3d ~= nil then
        mp.remove_key_binding("rift-home-3d-click")
        mp.remove_key_binding("rift-home-3d-right-click")
        mp.commandv("script-message", "osc-visibility", "auto", "no-osd")
        for _, property in ipairs(changed) do
            if before3d[property] ~= nil then
                mp.set_property(property, before3d[property])
            end
        end
        before3d = nil
    end
end)

local dir = os.getenv("XDG_RUNTIME_DIR") or ""
if dir == "" then
    return
end
local own = dir .. "/rift-home-mpv-" .. display .. "-" .. mp.get_property("pid") .. ".sock"
local existing = mp.get_property("input-ipc-server") or ""
if existing == "" then
    mp.set_property("input-ipc-server", own)
elseif not existing:find("rift%-home%-mpv%-[^/]*%.sock$") then
    -- Its own socket (yours, or an app's such as Syncplay's): Rift Home finds it through a link with Rift Home's name.
    local utils = require("mp.utils")
    local path = mp.command_native({"expand-path", existing}) or existing
    if not path:match("^/") then
        path = utils.join_path(utils.getcwd() or "/", path)
    end
    mp.command_native({name = "subprocess", args = {"ln", "-sfn", path, own}, playback_only = false, capture_stderr = true})
end
