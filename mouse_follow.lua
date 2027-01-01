-- OBS 插件：在来源菜单里增加“鼠标跟随显示器”，鼠标在哪个屏幕就显示哪个屏幕（仅 Windows）
local obs = obslua
local ffi = require("ffi")
local bit = require("bit")

local POLL_SECONDS = 0.05
local STAY_SECONDS = 0.2 -- 停留这么久才切换，避免鼠标只是路过中间屏幕时闪一下

ffi.cdef [[
typedef struct { long x, y; } MF_POINT;
typedef struct {
    unsigned long cbSize;
    long monitor[4], work[4];
    unsigned long flags;
    char device[32];
} MF_MONITORINFO;
typedef struct {
    unsigned long cb;
    char DeviceName[32];
    char DeviceString[128];
    unsigned long StateFlags;
    char DeviceID[128];
    char DeviceKey[128];
} MF_DISPLAY_DEVICE;
int GetCursorPos(MF_POINT *p);
void *MonitorFromPoint(MF_POINT p, unsigned long flags);
int GetMonitorInfoA(void *monitor, MF_MONITORINFO *info);
int EnumDisplayDevicesA(const char *device, unsigned long i, MF_DISPLAY_DEVICE *d, unsigned long flags);
]]
local user32 = ffi.load("user32")

-- 返回与 OBS 显示器采集的 monitor_id 相同的 ID
local function monitor_id(device)
    local d = ffi.new("MF_DISPLAY_DEVICE")
    d.cb = ffi.sizeof(d)
    if user32.EnumDisplayDevicesA(device, 0, d, 1) == 0 then return nil end
    return ffi.string(d.DeviceID)
end

local function all_monitor_ids()
    local ids, i = {}, 0
    local d = ffi.new("MF_DISPLAY_DEVICE")
    d.cb = ffi.sizeof(d)
    while user32.EnumDisplayDevicesA(nil, i, d, 0) ~= 0 do
        if bit.band(d.StateFlags, 1) == 1 then -- 已接入桌面
            local id = monitor_id(d.DeviceName)
            if id then table.insert(ids, id) end
        end
        i = i + 1
    end
    return ids
end

local last_handle, last_id = nil, nil
local function mouse_monitor_id()
    local p = ffi.new("MF_POINT")
    if user32.GetCursorPos(p) == 0 then return nil end -- 锁屏或 UAC 界面
    local handle = user32.MonitorFromPoint(p, 2)
    if handle ~= last_handle then -- 查询 ID 较慢，只在换屏幕时查
        local info = ffi.new("MF_MONITORINFO")
        info.cbSize = ffi.sizeof(info)
        if user32.GetMonitorInfoA(handle, info) == 0 then return nil end
        last_handle, last_id = handle, monitor_id(info.device)
    end
    return last_id
end

-- 每个屏幕对应一个内部的“显示器采集”，全部保持运行，切换时不会黑屏
local function add_child(data, id)
    local settings = obs.obs_data_create()
    obs.obs_data_set_string(settings, "monitor_id", id)
    local child = obs.obs_source_create_private("monitor_capture", "mouse_follow_monitor", settings)
    obs.obs_data_release(settings)
    data.children[id] = child
    if data.showing then obs.obs_source_inc_showing(child) end
end

-- 来源大小固定为画布大小，不会因为切换到不同分辨率的屏幕而跳动
local function update_size(data)
    local video = obs.obs_video_info()
    if obs.obs_get_video_info(video) then
        data.width, data.height = video.base_width, video.base_height
    end
end

local source = {
    id = "mouse_follow_monitor",
    type = obs.OBS_SOURCE_TYPE_INPUT,
    output_flags = bit.bor(obs.OBS_SOURCE_VIDEO, obs.OBS_SOURCE_CUSTOM_DRAW, obs.OBS_SOURCE_SRGB),
}

source.get_name = function() return "鼠标跟随显示器" end

source.create = function(settings, self)
    local data = { children = {}, showing = false, width = 1920, height = 1080, poll = 0, stay = 0 }
    update_size(data)
    for _, id in ipairs(all_monitor_ids()) do add_child(data, id) end
    data.current = mouse_monitor_id()
    return data
end

source.destroy = function(data)
    for _, child in pairs(data.children) do
        if data.showing then obs.obs_source_dec_showing(child) end
        obs.obs_source_release(child)
    end
    data.children = {}
end

source.show = function(data)
    if data.showing then return end
    data.showing = true
    for _, child in pairs(data.children) do obs.obs_source_inc_showing(child) end
end

source.hide = function(data)
    if not data.showing then return end
    data.showing = false
    for _, child in pairs(data.children) do obs.obs_source_dec_showing(child) end
end

source.get_width = function(data) return data.width end
source.get_height = function(data) return data.height end

source.video_tick = function(data, seconds)
    data.poll = data.poll + seconds
    if data.poll < POLL_SECONDS then return end
    local elapsed = data.poll
    data.poll = 0
    update_size(data) -- 切换配置文件可能改变画布大小

    local id = mouse_monitor_id()
    if id == nil or id == data.current then
        data.candidate = nil
    elseif id ~= data.candidate then
        data.candidate, data.stay = id, 0
        if not data.children[id] then add_child(data, id) end -- 新接上的屏幕
    else
        data.stay = data.stay + elapsed
        if data.stay >= STAY_SECONDS then
            data.current, data.candidate = id, nil
        end
    end
end

source.video_render = function(data, effect)
    local child = data.children[data.current]
    if child == nil then return end
    local w, h = obs.obs_source_get_width(child), obs.obs_source_get_height(child)
    if w == 0 or h == 0 then return end
    local scale = math.min(data.width / w, data.height / h)
    obs.gs_matrix_push()
    obs.gs_matrix_translate3f((data.width - w * scale) / 2, (data.height - h * scale) / 2, 0)
    obs.gs_matrix_scale3f(scale, scale, 1)
    obs.obs_source_video_render(child)
    obs.gs_matrix_pop()
end

obs.obs_register_source(source)

function script_description()
    return "在来源的“+”菜单里增加“鼠标跟随显示器”：鼠标在哪个屏幕，就显示哪个屏幕。"
end
