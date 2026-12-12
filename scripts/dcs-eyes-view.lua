-- DCS Eyes Saved Games view hook
if not DCS or type(DCS.setUserCallbacks) ~= "function" or
   not package or type(package.loadlib) ~= "function" or
   not os or type(os.getenv) ~= "function" then
    return
end

local disabled = os.getenv("DCS_EYES_DISABLE")
local local_app_data = os.getenv("LOCALAPPDATA")
local installed_dll = nil -- DCS Eyes installer path
if (disabled and disabled ~= "") or (not installed_dll and (not local_app_data or local_app_data == "")) then
    return
end

local dll = installed_dll or local_app_data .. [[\DcsEyes\dcs_eyes.dll]]
local function load_native(name)
    local ok, handler = pcall(package.loadlib, dll, name)
    if ok and type(handler) == "function" then
        return handler
    end
end

local show_menu = load_native("dcs_eyes_show_menu")
local show_pause = load_native("dcs_eyes_show_pause") or show_menu
local show_cockpit = load_native("dcs_eyes_show_cockpit")
local show_loadout = load_native("dcs_eyes_show_loadout")
local hide_loadout = load_native("dcs_eyes_hide_loadout")
local mission_start = load_native("dcs_eyes_mission_start")
local mission_stop = load_native("dcs_eyes_mission_stop")
local reset_panel_shortcut = load_native("dcs_eyes_reset_panel_shortcut")
if not show_menu or not show_cockpit then
    return
end

local callbacks = {}
local simulation_running = false
local mission_running = false
local loadout_visible = false
local loadout_dialog
local loadout_lookup_delay = 0
local cached_aircraft
local cached_catalog
local argument_ids

local view_enabled = load_native("dcs_eyes_cockpit_view_enabled")
local get_arguments = load_native("dcs_eyes_cockpit_arguments")
local get_catalog_version = load_native("dcs_eyes_cockpit_catalog_version")
local scan_cockpits = load_native("dcs_eyes_scan_cockpits")
local submit_view = load_native("dcs_eyes_submit_cockpit_view")
local can_sample = view_enabled and get_arguments and submit_view

local function reset_view(failure)
    cached_aircraft = nil
    cached_catalog = nil
    argument_ids = nil
    if submit_view then
        pcall(submit_view, failure or "")
    end
end

local function finite(value)
    return type(value) == "number" and value == value and math.abs(value) < math.huge
end

local function append_numbers(fields, ...)
    for index = 1, select("#", ...) do
        local value = select(index, ...)
        if not finite(value) then
            return false
        end
        -- Lua's printf conversion follows the process locale.
        fields[#fields + 1] = (string.format("%.17g", value):gsub(",", "."))
    end
    return true
end

local function append_vector(fields, vector)
    return type(vector) == "table" and append_numbers(fields, vector.x, vector.y, vector.z)
end

local function read_seat()
    if type(Export.LoGetPlayerSeat) == "function" then
        local ok, seat = pcall(Export.LoGetPlayerSeat)
        if ok and finite(seat) and seat >= 0 and seat <= 2147483647 and seat == math.floor(seat) then
            return seat
        end
    end
    return -1
end

local function append_arguments(fields, aircraft)
    local catalog = get_catalog_version and get_catalog_version()
    if cached_aircraft ~= aircraft or cached_catalog ~= catalog then
        cached_aircraft = aircraft
        cached_catalog = catalog
        argument_ids = {}
        local ids = get_arguments(aircraft)
        if type(ids) == "string" then
            for id in string.gmatch(ids, "%d+") do
                argument_ids[#argument_ids + 1] = tonumber(id)
            end
        end
    end
    if #argument_ids == 0 or type(Export.GetDevice) ~= "function" then
        return
    end

    -- Reacquire the main panel after each simulation frame. Its handle is tied to the current slot.
    local device = Export.GetDevice(0)
    if (type(device) ~= "table" and type(device) ~= "userdata") or
       type(device.update_arguments) ~= "function" or type(device.get_argument_value) ~= "function" then
        return
    end
    device:update_arguments()
    for _, id in ipairs(argument_ids) do
        local ok, value = pcall(device.get_argument_value, device, id)
        if ok and finite(value) and math.abs(value) <= 3.4028234663852886e38 then
            append_numbers(fields, id, value)
        end
    end
end

local function ownship_export_allowed()
    if type(Export.LoIsOwnshipExportAllowed) ~= "function" then
        return true
    end
    if type(DCS.isMultiplayer) == "function" then
        local ok, multiplayer = pcall(DCS.isMultiplayer)
        if ok and multiplayer == false then
            return true
        end
    end
    return Export.LoIsOwnshipExportAllowed()
end

local function read_ownship()
    if type(Export) ~= "table" or type(Export.LoGetSelfData) ~= "function" then
        return nil, "!exports_missing"
    end
    if not ownship_export_allowed() then
        return nil, "!export_denied"
    end

    local ownship = Export.LoGetSelfData()
    if type(ownship) ~= "table" or type(ownship.Name) ~= "string" or
       #ownship.Name == 0 or #ownship.Name > 128 or string.find(ownship.Name, "%c") then
        return nil, "!ownship_unavailable"
    end
    return ownship
end

local function sample_view(generation, ownship)
    if type(Export.LoGetCameraPosition) ~= "function" then
        return nil, "!exports_missing"
    end
    local camera = Export.LoGetCameraPosition()
    if type(camera) ~= "table" then
        return nil, "!camera_unavailable"
    end

    -- This field order matches read_sample in cockpit_view.cpp.
    local fields = {generation, ownship.Name, tostring(read_seat())}
    if not append_vector(fields, ownship.Position) or
       not append_numbers(fields, ownship.Heading, ownship.Pitch, ownship.Bank) or
       not append_vector(fields, camera.p) or not append_vector(fields, camera.x) or
       not append_vector(fields, camera.y) or not append_vector(fields, camera.z) then
        return nil, "!invalid_pose"
    end
    pcall(append_arguments, fields, ownship.Name)
    return table.concat(fields, "\t")
end

local function read_visibility(widget)
    if type(widget) ~= "table" and type(widget) ~= "userdata" then
        return nil
    end
    local ok, result = pcall(function()
        local visible = widget.isVisible or widget.getVisible
        if type(visible) == "function" then
            return visible(widget)
        end
    end)
    if ok and type(result) == "boolean" then
        return result
    end
end

local function closed_over_visibility(fn, depth)
    if not debug or type(debug.getupvalue) ~= "function" or type(fn) ~= "function" then
        return nil
    end
    for index = 1, 16 do
        local name, value = debug.getupvalue(fn, index)
        if not name then
            break
        end
        if name:lower():match("^window_?$") or name:lower():match("^dialog_?$") then
            local visible = read_visibility(value)
            if visible ~= nil then
                return visible
            end
        elseif depth > 0 and type(value) == "function" then
            local visible = closed_over_visibility(value, depth - 1)
            if visible ~= nil then
                return visible
            end
        end
    end
end

local function is_loadout_visible()
    -- Only inspect DCS's own loaded widgets. Requiring the module could instantiate another dialog.
    local dialog = MissionResourcesDialog or loadout_dialog
    if type(dialog) ~= "table" then
        if loadout_lookup_delay > 0 then
            loadout_lookup_delay = loadout_lookup_delay - 1
            return nil
        end
        loadout_lookup_delay = 59
        for name, value in pairs(package.loaded or {}) do
            if type(name) == "string" and type(value) == "table" then
                local leaf = name:gsub("%.lua$", ""):match("[^./\\]+$")
                if leaf and leaf:lower() == "missionresourcesdialog" then
                    dialog = value
                    break
                end
            end
        end
    end
    if type(dialog) ~= "table" then
        return nil
    end
    loadout_dialog = dialog
    local visible = read_visibility(dialog)
    if visible == nil then
        visible = read_visibility(dialog.window or dialog.window_ or dialog.dialog)
    end
    if visible == nil then
        visible = closed_over_visibility(dialog.show, 1)
    end
    return visible
end

local function update_loadout(visible)
    if show_loadout and hide_loadout and type(visible) == "boolean" and visible ~= loadout_visible then
        local ok = pcall(visible and show_loadout or hide_loadout)
        if ok then
            loadout_visible = visible
        end
    end
end

function callbacks.onSimulationFrame()
    if mission_running and show_loadout and hide_loadout then
        local ok, visible = pcall(is_loadout_visible)
        if ok then
            update_loadout(visible)
        end
    end
    if not simulation_running then
        return
    end
    if not can_sample then
        return
    end
    local enabled_ok, generation = pcall(view_enabled)
    if not enabled_ok or type(generation) ~= "string" then
        return
    end
    local ownship_ok, ownship, failure = pcall(read_ownship)
    if not ownship_ok or not ownship then
        reset_view(generation .. "\t" .. (ownship_ok and failure or "!export_error"))
        return
    end
    local sample_ok, payload, issue = pcall(sample_view, generation, ownship)
    if sample_ok and payload then
        pcall(submit_view, payload)
    else
        reset_view(generation .. "\t" .. (sample_ok and issue or "!export_error"))
    end
end

if can_sample then
    function callbacks.onPlayerChangeSlot(player_id)
        if net and type(net.get_my_player_id) == "function" then
            local ok, local_id = pcall(net.get_my_player_id)
            if ok and type(local_id) == "number" and player_id == local_id then
                reset_view()
                if reset_panel_shortcut then pcall(reset_panel_shortcut) end
            end
        end
    end

    function callbacks.onGameEvent(event, player_id)
        if event == "change_slot" and net and type(net.get_my_player_id) == "function" then
            local ok, local_id = pcall(net.get_my_player_id)
            if ok and player_id == local_id then
                reset_view()
                if reset_panel_shortcut then pcall(reset_panel_shortcut) end
            end
        end
    end
end

function callbacks.onMissionLoadBegin()
    mission_running = false
    simulation_running = false
    update_loadout(false)
    loadout_dialog = nil
    loadout_lookup_delay = 0
    reset_view()
    pcall(show_menu)
end

function callbacks.onSimulationStart()
    if mission_start then
        pcall(mission_start)
    end
    mission_running = true
    simulation_running = false
    update_loadout(false)
    reset_view()
    if type(DCS.getPause) == "function" then
        local ok, paused = pcall(DCS.getPause)
        if ok and paused then
            pcall(show_pause)
            return
        end
    end
    simulation_running = true
    pcall(show_cockpit)
end

function callbacks.onSimulationPause()
    simulation_running = false
    reset_view()
    pcall(show_pause)
end

function callbacks.onSimulationResume()
    reset_view()
    simulation_running = true
    pcall(show_cockpit)
end

function callbacks.onSimulationStop()
    if mission_stop then
        pcall(mission_stop)
    end
    mission_running = false
    simulation_running = false
    update_loadout(false)
    loadout_dialog = nil
    reset_view()
    pcall(show_menu)
end

if pcall(DCS.setUserCallbacks, callbacks) then
    reset_view()
    pcall(show_menu)
    if scan_cockpits then
        local profile = ""
        if lfs and type(lfs.writedir) == "function" then
            local ok, path = pcall(lfs.writedir)
            if ok and type(path) == "string" then
                profile = path
            end
        end
        pcall(scan_cockpits, profile)
    end
end
