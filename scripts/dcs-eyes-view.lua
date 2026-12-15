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
local mission_start = load_native("dcs_eyes_mission_start")
local mission_stop = load_native("dcs_eyes_mission_stop")
local reset_menu_override = load_native("dcs_eyes_reset_menu_override")
if not show_menu or not show_cockpit then
    return
end

local callbacks = {}
local simulation_running = false
local cached_aircraft
local cached_catalog
local argument_ids

local view_enabled = load_native("dcs_eyes_cockpit_view_enabled")
local get_arguments = load_native("dcs_eyes_cockpit_arguments")
local get_catalog_version = load_native("dcs_eyes_cockpit_catalog_version")
local scan_cockpits = load_native("dcs_eyes_scan_cockpits")
local submit_view = load_native("dcs_eyes_submit_cockpit_view")
local can_sample = view_enabled and get_arguments and submit_view

local previous_pose
local function reset_view(failure)
    previous_pose = nil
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

local function read_ownship()
    if type(Export) ~= "table" or type(Export.LoGetSelfData) ~= "function" then
        return nil, "!exports_missing"
    end
    if type(Export.LoIsOwnshipExportAllowed) ~= "function" or Export.LoIsOwnshipExportAllowed() ~= true then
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

-- The exported camera can refer to the previous ownship pose (P1R1).
-- Send the previous aircraft transform alongside the current camera sample.
-- A gap, reset, seat change or denied export invalidates the pair.
local pose_sequence = 0
local function paired_pose(generation, ownship, payload)
    local prior = previous_pose
    previous_pose = nil
    local t, wall = Export.LoGetModelTime(), DCS.getRealTime()
    if not finite(t) or not finite(wall) then return end
    local seat = payload:match("^[^\t]+\t[^\t]+\t([^\t]+)")
    if not seat then return end
    local pose = {}
    if not append_vector(pose, ownship.Position) or
       not append_numbers(pose, ownship.Heading, ownship.Pitch, ownship.Bank) then return end
    previous_pose = {id = pose_sequence, gen = generation, name = ownship.Name, seat = seat,
                     t = t, wall = wall, pose = pose}
    if not prior or prior.id + 1 ~= pose_sequence or prior.gen ~= generation or prior.name ~= ownship.Name or
       prior.seat ~= seat or t <= prior.t or t - prior.t >= 0.1 or wall <= prior.wall or wall - prior.wall >= 0.1 then
        return
    end
    local fields = {tostring(pose_sequence)}
    append_numbers(fields, t, t - prior.t)
    return table.concat(fields, "\t") .. "\t" .. table.concat(prior.pose, "\t")
end

function callbacks.onSimulationFrame()
    pose_sequence = pose_sequence + 1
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
        local pair_ok, extra = pcall(paired_pose, generation, ownship, payload)
        if pair_ok then
            pcall(submit_view, payload, extra)
        else
            reset_view(generation .. "\t!export_error")
        end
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
                if reset_menu_override then pcall(reset_menu_override) end
            end
        end
    end

    function callbacks.onGameEvent(event, player_id)
        if event == "change_slot" and net and type(net.get_my_player_id) == "function" then
            local ok, local_id = pcall(net.get_my_player_id)
            if ok and player_id == local_id then
                reset_view()
                if reset_menu_override then pcall(reset_menu_override) end
            end
        end
    end
end

function callbacks.onMissionLoadBegin()
    simulation_running = false
    reset_view()
    pcall(show_menu)
end

function callbacks.onSimulationStart()
    if mission_start then
        pcall(mission_start)
    end
    simulation_running = false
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
    simulation_running = false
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
