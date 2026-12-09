-- Runs the clickable data script of an aircraft outside the game and prints the control table.
--
--   luae.exe dump_elements.lua <cockpit script folder> <common cockpit script folder> [<module folder>]
--
-- The folders end with a path separator. The game's own scripts are executed unmodified, so the
-- result is what DCS itself uses; only the few things the scripts expect from the running game
-- are stubbed.
--
-- Lines that start with "#view" give the pilot's eye point of a seat, from the module's Views.lua:
--   #view  seat  eye x y z  cockpit local point x y z  head limits x y z
-- Every other line is one control, tab separated:
--   name, hint, device, commands, animation arguments, argument values, argument limits,
--   classes, updatable, use_OBB, gain, relative
-- Lists are joined with "|".

local scriptFolder = arg[1]
local commonFolder = arg[2]
local moduleFolder = arg[3]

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
    return { translate = function(text) return text end }
end

-- Options of the running game are not available here; nil means "not set".
get_option_value = function() return nil end
get_plugin_option_value = function() return nil end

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
if moduleFolder then
    local loaded, problem = pcall(dofile, moduleFolder .. "/Views.lua")
    if loaded and ViewSettings and ViewSettings.Cockpit then
        for seat, view in ipairs(ViewSettings.Cockpit) do
            local limits = view.limits_6DOF or view.limits_6dof or {}
            io.write(table.concat({
                "#view", tostring(seat), numbers(view.EyePoint), numbers(view.CockpitLocalPoint),
                numbers(limits.x), numbers(limits.y), numbers(limits.z),
            }, "\t"), "\n")
        end
    else
        io.stderr:write("Views.lua of the module could not be read: ", tostring(problem), "\n")
    end
end

-- Definitions the game loads for every cockpit before the clickable data.
dofile(commonFolder .. "clickable_common.lua")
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
