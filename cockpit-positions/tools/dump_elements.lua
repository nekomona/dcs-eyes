-- Runs the clickable data script of an aircraft outside the game and prints the control table.
--
--   luae.exe dump_elements.lua <cockpit folder> <common folder> [<view root> [<view file> [--views-only|--controls [<variant>]]]]
--
-- The folders end with a path separator. The game's own scripts are executed unmodified, so the
-- result is what DCS itself uses; only the few things the scripts expect from the running game
-- are stubbed.
--
-- Lines that start with "#view" give the pilot's eye point of a seat, from the selected view script:
--   #view  seat  eye x y z  cockpit local point x y z  head limits x y z
-- An optional "#anchor" line gives the common cockpit model origin in aircraft coordinates.
-- Every other line is one control, tab separated:
--   name, hint, device, commands, animation arguments, argument values, argument limits,
--   classes, updatable, use_OBB, gain, relative
-- Lists are joined with "|".

local scriptFolder = arg[1]
local commonFolder = arg[2]
local moduleFolder = arg[3]
local variant = arg[6]

LockOn_Options = {
    script_path = scriptFolder,
    common_script_path = commonFolder,
    init_conditions = {},
    flight = {},
    date_time = {},
    weather = {},
}
package.path = package.path .. ";" .. commonFolder .. "?.lua;" .. scriptFolder .. "?.lua"

-- The translation function returns its argument; the hints are then the English texts.
_ = function(text) return text end
package.preload["i_18n"] = function()
    return {
        translate = function(text) return text end,
        get_locale = function() return "en", "US" end,
    }
end

-- Options of the running game are not available here; nil means "not set".
get_option_value = function() return nil end
get_plugin_option_value = function() return nil end
get_aircraft_property_or_nil = function() return nil end
if variant then
    get_aircraft_type = function() return variant end
    if variant:match("^F%-14") then
        -- All four installed variants refer to the same Heatblur plugin, not their unit ID.
        get_sim_plugin_path = function(name)
            if name == "F-14B by Heatblur Simulations" then
                return (moduleFolder:gsub("[/\\]+$", ""))
            end
        end
    end
end

local function numbers(value)
    if value == nil then
        return ""
    end
    if type(value) ~= "table" then
        return tostring(value)
    end
    local parts = {}
    for _, item in ipairs(value) do
        parts[#parts + 1] = tostring(item)
    end
    return table.concat(parts, " ")
end

-- The eye point of every seat, from the view settings of the module.
if moduleFolder and arg[4] ~= "" then
    local path = arg[4] or (moduleFolder .. "/Views.lua")
    -- Nested view scripts may use the same module-relative includes as entry.lua.
    local previousPath = current_mod_path
    current_mod_path = moduleFolder:gsub("[/\\]+$", "")
    local loaded, result = pcall(dofile, path)
    current_mod_path = previousPath
    local settings = ViewSettings or result
    if loaded and type(settings) == "table" and type(settings.Cockpit) == "table" then
        -- Sparse stations must keep their DCS seat numbers, not be renumbered by a search.
        local ids = {}
        for id in pairs(settings.Cockpit) do
            if type(id) == "number" and id > 0 then ids[#ids + 1] = id end
        end
        table.sort(ids)
        local anchor = settings.Cockpit.CockpitAnchorPoint
        if anchor then io.write("#anchor\t", numbers(anchor), "\n") end
        for _, seat in ipairs(ids) do
            local view = settings.Cockpit[seat]
            local limits = view.limits_6DOF or view.limits_6dof or {}
            io.write(table.concat({
                "#view", tostring(seat), numbers(view.EyePoint), numbers(view.CockpitLocalPoint),
                numbers(limits.x), numbers(limits.y), numbers(limits.z),
            }, "\t"), "\n")
        end
    else
        io.stderr:write(loaded and "missing ViewSettings.Cockpit" or tostring(result), "\n")
    end
end
if arg[5] == "--views-only" then return end

-- Definitions the game loads for every cockpit before the clickable data.
dofile(commonFolder .. "clickable_common.lua")
if variant == "L-39C" or variant == "L-39ZA" then
    -- device_init.lua loads these in order before clickabledata.lua. Use the standard sight.
    get_aircraft_property = function(name)
        if name == "DismountGunSight" then return 0 end
    end
    dofile(scriptFolder .. "devices.lua")
    dofile(scriptFolder .. "config.lua")
end
dofile(scriptFolder .. "clickabledata.lua")

local function list(value)
    if value == nil then
        return ""
    end
    if type(value) ~= "table" then
        return tostring(value)
    end
    local parts = {}
    for _, item in ipairs(value) do
        if type(item) == "table" then
            parts[#parts + 1] = numbers(item):gsub(" ", ":")
        else
            parts[#parts + 1] = tostring(item)
        end
    end
    return table.concat(parts, "|")
end

local function clean(text)
    return (tostring(text or ""):gsub("[%s\r\n]+", " "))
end

local names = {}
for name in pairs(elements) do
    names[#names + 1] = name
end
table.sort(names)

for _, name in ipairs(names) do
    local element = elements[name]
    if type(element) == "table" then
        io.write(table.concat({
            name,
            clean(element.hint),
            list(element.device),
            list(element.action or element.command),
            list(element.arg),
            list(element.arg_value),
            list(element.arg_lim),
            list(element.class or element.class_type),
            element.updatable and "1" or "0",
            element.use_OBB and "1" or "0",
            list(element.gain),
            list(element.relative),
        }, "\t"), "\n")
    end
end
