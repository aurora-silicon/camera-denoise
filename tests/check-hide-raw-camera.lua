-- SPDX-License-Identifier: MIT
--
-- Unit test for data/aurora-hide-raw-camera.lua covering unrestricted desktop
-- clients, portal clients (host and sandboxed), portal permission-store grants,
-- denials, live changes, gating, filter start/stop/restart lifecycles, and
-- legacy WirePlumber fallback (without PermissionManager).

local script_path = assert (arg [1], "usage: lua check-hide-raw-camera.lua <script>")

local function assert_eq (actual, expected, msg)
  if actual ~= expected then
    error (string.format ("%s: expected %s, got %s",
      msg or "assertion failed", tostring (expected), tostring (actual)), 2)
  end
end

local function make_client (props)
  local c = {
    properties = props,
    perms = {},
  }
  function c:get_property (k)
    return self.properties [k]
  end
  function c:update_permissions (tbl)
    for k, v in pairs (tbl) do
      assert (type (v) == "string",
        "client:update_permissions expects a string mode, got " .. type (v))
      self.perms [k] = v
    end
  end
  return c
end

local function make_node (id, bound_id, props)
  return { type = "node", id = id, ["bound-id"] = bound_id, properties = props }
end

local function interest_matches (interest, obj)
  if interest == nil then
    return true
  end
  if interest.type ~= nil and (obj.type or "node") ~= interest.type then
    return false
  end
  local p = obj and obj.properties or {}
  for _, c in ipairs (interest) do
    local key, op, val = c [1], c [2], c [3]
    if op == "=" and p [key] ~= val then
      return false
    end
  end
  return true
end

local function run_select_access (hook, client, initial_pm, effective_access,
    default_permissions)
  local data = {
    ["permission-manager"] = initial_pm,
    ["effective-access"] = effective_access,
    ["default-permissions"] = default_permissions,
  }
  local ev = {
    get_subject = function () return client end,
    get_data = function (_, k) return data [k] end,
    set_data = function (_, k, v) data [k] = v end,
  }
  hook.execute (ev)
  return data ["permission-manager"]
end

local function make_om_factory (list)
  return function (spec)
    local om = {
      spec = spec,
      items = {},
      handlers = {},
      activated = false,
    }
    function om:connect (sig, fn)
      self.handlers [sig] = self.handlers [sig] or {}
      table.insert (self.handlers [sig], fn)
    end
    function om:activate ()
      self.activated = true
    end
    function om:iterate ()
      local idx = 0
      return function ()
        idx = idx + 1
        return self.items [idx]
      end
    end
    function om:emit (sig, obj)
      for _, fn in ipairs (self.handlers [sig] or {}) do
        fn (self, obj)
      end
    end
    function om:add (obj)
      table.insert (self.items, obj)
      self:emit ("object-added", obj)
    end
    function om:remove (obj)
      for i, cur in ipairs (self.items) do
        if cur == obj then
          table.remove (self.items, i)
          break
        end
      end
      self:emit ("object-removed", obj)
    end
    table.insert (list, om)
    return om
  end
end

local function make_pm_factory (list)
  return function ()
    local pm = {
      default_perm = Perm.NONE,
      matches = {},
      handlers = {},
      update_count = 0,
      activated = false,
    }
    function pm:set_default_permissions (p)
      assert (type (p) == "number",
        "invalid permission argument: expected number, got " .. tostring (p))
      self.default_perm = p
    end
    function pm:add_interest_match (cb, interest)
      table.insert (self.matches, { cb = cb, interest = interest })
      return #self.matches
    end
    function pm:connect (sig, fn)
      self.handlers [sig] = self.handlers [sig] or {}
      table.insert (self.handlers [sig], fn)
    end
    function pm:activate (_, cb)
      self.activated = true
      if cb then cb (self, nil) end
    end
    function pm:update_permissions () self.update_count = self.update_count + 1 end
    function pm:eval (client, obj)
      local res = self.default_perm
      for _, m in ipairs (self.matches) do
        if interest_matches (m.interest, obj) then
          res = m.cb (self, client, obj)
          assert (type (res) == "number",
            "invalid permission return: expected number, got " .. tostring (res))
        end
      end
      return res
    end
    table.insert (list, pm)
    return pm
  end
end

-- ============================================================================
-- Suite 1: WirePlumber 0.5.16+ PermissionManager path (with Perm.INVALID)
-- ============================================================================
do
  Perm = { NONE = 0, RX = 5, ALL = 510, INVALID = 0xffffffff }
  Features = { ALL = 1 }
  Log = {
    open_topic = function ()
      return { info = function () end, warning = function () end, debug = function () end }
    end,
  }
  function Constraint (t) return t end
  function Interest (t) return t end
  function EventInterest (t) return t end

  local object_managers = {}
  ObjectManager = make_om_factory (object_managers)

  local perm_store = {
    ["org.mozilla.firefox"] = { "yes" },
    ["org.example.denied"] = { "no" },
  }
  local pps_handlers = {}
  local pps_plugin_mock = {
    call = function (_, method, tbl, id)
      assert_eq (method, "lookup", "pps method")
      assert_eq (tbl, "devices", "pps table")
      assert_eq (id, "camera", "pps id")
      return perm_store
    end,
    connect = function (_, sig, fn)
      pps_handlers [sig] = pps_handlers [sig] or {}
      table.insert (pps_handlers [sig], fn)
    end,
  }
  Plugin = {
    find = function (name)
      if name == "portal-permissionstore" then
        return pps_plugin_mock
      end
      return nil
    end,
  }

  local created_pms = {}
  PermissionManager = make_pm_factory (created_pms)

  local registered_hooks = {}
  function SimpleEventHook (spec)
    return {
      spec = spec,
      register = function () registered_hooks [spec.name] = spec end,
    }
  end

  dofile (script_path)

  assert_eq (#object_managers, 1, "only nodes_om active under PermissionManager")
  local nodes_om_ref = object_managers [1]
  assert (nodes_om_ref.activated, "nodes_om activated")
  assert_eq (#created_pms, 2, "portal_pm + default_pm created")
  local pm_portal = created_pms [1]
  local pm_default = created_pms [2]
  assert (pm_portal.activated and pm_default.activated, "both PMs pre-activated")
  assert_eq (pm_portal.default_perm, Perm.INVALID,
    "portal_pm default permissions must be Perm.INVALID (leave PW_ID_ANY untouched)")
  assert_eq (pm_default.default_perm, Perm.ALL,
    "default_pm default permissions must be Perm.ALL")

  local portal_hook = assert (registered_hooks ["client/aurora-portal-camera-access"])
  local default_hook = assert (registered_hooks ["client/aurora-default-camera-access"])
  assert_eq (portal_hook.before, "client/find-portal-access", "portal hook before")
  assert_eq (default_hook.before, "client/find-default-access", "default hook before")

  local unrestricted = make_client {
    ["pipewire.access"] = "unrestricted",
    ["application.name"] = "Snapshot",
  }
  local default_access_client = make_client {
    ["pipewire.access"] = "default",
    ["application.name"] = "pw-dump",
  }
  local restricted_client = make_client {
    ["pipewire.access"] = "restricted",
    ["application.name"] = "Restricted App",
  }
  local flatpak_client = make_client {
    ["pipewire.access"] = "default",
    ["pipewire.sec.flatpak"] = "true",
    ["application.name"] = "Flatpak App",
  }
  local denoise_client = make_client {
    ["pipewire.access"] = "unrestricted",
    ["application.name"] = "aurora-camera-denoise",
  }
  local wp_daemon = make_client {
    ["pipewire.access"] = "unrestricted",
    ["wireplumber.daemon"] = "true",
    ["application.name"] = "WirePlumber",
  }
  local portal_host_firefox = make_client {
    ["pipewire.access"] = "portal",
    ["pipewire.access.portal.app_id"] = "",
    ["pipewire.access.portal.media_roles"] = "Camera",
    ["application.name"] = "Firefox",
  }
  local portal_host_screencast = make_client {
    ["pipewire.access"] = "portal",
    ["pipewire.access.portal.app_id"] = "",
    ["pipewire.access.portal.media_roles"] = "Screen",
    ["application.name"] = "OBS ScreenCast",
  }
  local portal_host_no_roles = make_client {
    ["pipewire.access"] = "portal",
    ["pipewire.access.portal.app_id"] = "",
    ["application.name"] = "Host Portal Missing Roles",
  }
  local portal_host_multi_role = make_client {
    ["pipewire.access"] = "portal",
    ["pipewire.access.portal.app_id"] = "",
    ["pipewire.access.portal.media_roles"] = "Audio, Camera",
    ["application.name"] = "Host Multi-role Camera App",
  }
  local portal_sandboxed_allowed = make_client {
    ["pipewire.access"] = "portal",
    ["pipewire.access.portal.app_id"] = "org.mozilla.firefox",
    ["pipewire.access.portal.media_roles"] = "Camera",
    ["application.name"] = "Firefox Flatpak",
  }
  local portal_sandboxed_denied = make_client {
    ["pipewire.access"] = "portal",
    ["pipewire.access.portal.app_id"] = "org.example.denied",
    ["pipewire.access.portal.media_roles"] = "Camera",
    ["application.name"] = "Denied App",
  }
  local portal_daemon = make_client {
    ["pipewire.access"] = "portal",
    ["pipewire.access.portal.is_portal"] = "yes",
    ["application.name"] = "xdg-desktop-portal",
  }
  local portal_no_appid = make_client {
    ["pipewire.access"] = "portal",
    ["pipewire.access.portal.media_roles"] = "Camera",
    ["application.name"] = "Portal Missing App ID",
  }
  local portal_screencast = make_client {
    ["pipewire.access"] = "portal",
    ["pipewire.access.portal.app_id"] = "org.mozilla.firefox",
    ["pipewire.access.portal.media_roles"] = "Screen",
    ["application.name"] = "Firefox ScreenCast",
  }
  local portal_no_roles = make_client {
    ["pipewire.access"] = "portal",
    ["pipewire.access.portal.app_id"] = "org.mozilla.firefox",
    ["application.name"] = "Portal Missing Roles",
  }
  local portal_multi_role = make_client {
    ["pipewire.access"] = "portal",
    ["pipewire.access.portal.app_id"] = "org.mozilla.firefox",
    ["pipewire.access.portal.media_roles"] = "Audio, Camera",
    ["application.name"] = "Multi-role Camera App",
  }

  -- 1. select-access routing
  assert_eq (run_select_access (portal_hook, portal_host_firefox, nil), pm_portal, "host portal -> portal_pm")
  assert_eq (run_select_access (portal_hook, portal_sandboxed_allowed, nil), pm_portal, "allowed portal -> portal_pm")
  assert_eq (run_select_access (portal_hook, portal_sandboxed_denied, nil), pm_portal, "denied portal -> portal_pm")
  assert_eq (run_select_access (portal_hook, portal_daemon, nil), nil, "portal daemon untouched")
  assert_eq (run_select_access (portal_hook, unrestricted, nil), nil, "unrestricted skips portal hook")
  assert_eq (run_select_access (default_hook, unrestricted, nil), pm_default, "unrestricted -> default_pm")
  assert_eq (run_select_access (default_hook, default_access_client, nil), pm_default, "default -> default_pm")
  assert_eq (run_select_access (default_hook, restricted_client, nil), nil, "restricted untouched")
  assert_eq (run_select_access (default_hook, flatpak_client, nil), nil, "flatpak untouched")
  assert_eq (run_select_access (default_hook, denoise_client, nil), nil, "denoise client untouched")
  assert_eq (run_select_access (default_hook, wp_daemon, nil), nil, "wireplumber daemon untouched")
  local existing_pm = {}
  assert_eq (run_select_access (portal_hook, portal_host_firefox, existing_pm), existing_pm, "config PM preserved (portal)")
  assert_eq (run_select_access (default_hook, unrestricted, existing_pm), existing_pm, "config PM preserved (default)")

  local raw_node = make_node (10, 100, {
    ["node.name"] = "v4l2_input.platform-580000000.isp",
    ["media.class"] = "Video/Source",
    ["media.role"] = "Camera",
  })
  local usb_node = make_node (11, 101, {
    ["node.name"] = "v4l2_input.usb-webcam",
    ["media.class"] = "Video/Source",
    ["media.role"] = "Camera",
  })
  local filter_node = make_node (20, 200, {
    ["node.name"] = "aurora_camera_denoise.v4l2_input.platform-580000000.isp",
    ["media.class"] = "Video/Source",
    ["media.role"] = "Camera",
    ["aurora.camera-denoise"] = "output",
    ["aurora.camera-denoise.source"] = "v4l2_input.platform-580000000.isp",
  })
  local screencast_node = make_node (30, 300, {
    ["node.name"] = "xdg-desktop-portal.screencast",
    ["media.class"] = "Video/Source",
  })
  local audio_node = make_node (31, 301, {
    ["node.name"] = "alsa_output.speakers",
    ["media.class"] = "Audio/Sink",
  })

  -- 2. Baseline: raw camera present, filter stopped
  nodes_om_ref:add (raw_node)
  nodes_om_ref:add (usb_node)
  assert_eq (pm_default:eval (unrestricted, raw_node), Perm.ALL, "baseline unrestricted sees raw")
  assert_eq (pm_default:eval (unrestricted, audio_node), Perm.ALL, "baseline unrestricted sees audio")
  assert_eq (pm_portal:eval (portal_host_firefox, raw_node), Perm.ALL, "baseline host portal sees raw")
  assert_eq (pm_portal:eval (portal_host_firefox, screencast_node), Perm.INVALID,
    "host portal non-camera node untouched")
  assert_eq (pm_portal:eval (portal_host_firefox, audio_node), Perm.INVALID,
    "host portal audio node untouched")
  assert_eq (pm_portal:eval (portal_sandboxed_allowed, raw_node), Perm.ALL, "baseline allowed portal sees raw")
  assert_eq (pm_portal:eval (portal_sandboxed_allowed, screencast_node), Perm.INVALID,
    "allowed portal non-camera node untouched")
  assert_eq (pm_portal:eval (portal_multi_role, raw_node), Perm.ALL, "baseline multi-role portal sees raw")
  assert_eq (pm_portal:eval (portal_sandboxed_denied, raw_node), Perm.NONE, "baseline denied portal blocked")
  assert_eq (pm_portal:eval (portal_daemon, raw_node), Perm.INVALID, "baseline portal daemon untouched")
  assert_eq (pm_portal:eval (portal_no_appid, raw_node), Perm.INVALID, "baseline missing app_id untouched")
  assert_eq (pm_portal:eval (portal_host_screencast, raw_node), Perm.INVALID,
    "baseline host screencast portal untouched")
  assert_eq (pm_portal:eval (portal_host_no_roles, raw_node), Perm.INVALID,
    "baseline host missing media_roles untouched")
  assert_eq (pm_portal:eval (portal_host_multi_role, raw_node), Perm.ALL,
    "baseline host multi-role portal sees raw")
  assert_eq (pm_portal:eval (portal_screencast, raw_node), Perm.INVALID, "baseline screencast portal untouched")
  assert_eq (pm_portal:eval (portal_no_roles, raw_node), Perm.INVALID, "baseline missing media_roles untouched")

  -- 3. Filter starts
  local prev_p, prev_d = pm_portal.update_count, pm_default.update_count
  nodes_om_ref:add (filter_node)
  assert (pm_portal.update_count > prev_p and pm_default.update_count > prev_d, "both PMs refreshed on start")
  assert_eq (pm_default:eval (unrestricted, raw_node), Perm.NONE, "unrestricted raw hidden")
  assert_eq (pm_default:eval (unrestricted, filter_node), Perm.ALL, "unrestricted filter visible")
  assert_eq (pm_default:eval (unrestricted, usb_node), Perm.ALL, "unrestricted USB visible")
  assert_eq (pm_portal:eval (portal_host_firefox, raw_node), Perm.NONE, "host portal raw hidden")
  assert_eq (pm_portal:eval (portal_host_firefox, filter_node), Perm.ALL, "host portal filter visible")
  assert_eq (pm_portal:eval (portal_host_firefox, usb_node), Perm.ALL, "host portal USB visible")
  assert_eq (pm_portal:eval (portal_host_multi_role, raw_node), Perm.NONE, "host multi-role portal raw hidden")
  assert_eq (pm_portal:eval (portal_host_multi_role, filter_node), Perm.ALL, "host multi-role portal filter visible")
  assert_eq (pm_portal:eval (portal_sandboxed_allowed, raw_node), Perm.NONE, "allowed portal raw hidden")
  assert_eq (pm_portal:eval (portal_sandboxed_allowed, filter_node), Perm.ALL, "allowed portal filter visible")
  assert_eq (pm_portal:eval (portal_multi_role, raw_node), Perm.NONE, "multi-role portal raw hidden")
  assert_eq (pm_portal:eval (portal_multi_role, filter_node), Perm.ALL, "multi-role portal filter visible")
  assert_eq (pm_portal:eval (portal_sandboxed_denied, raw_node), Perm.NONE, "denied portal raw hidden")
  assert_eq (pm_portal:eval (portal_sandboxed_denied, filter_node), Perm.NONE, "denied portal filter hidden")
  -- Non-camera / exempt portal clients must stay Perm.INVALID even while raw is hidden
  assert_eq (pm_portal:eval (portal_daemon, raw_node), Perm.INVALID, "portal daemon raw untouched while hidden")
  assert_eq (pm_portal:eval (portal_daemon, filter_node), Perm.INVALID, "portal daemon filter untouched")
  assert_eq (pm_portal:eval (portal_no_appid, raw_node), Perm.INVALID, "missing app_id raw untouched while hidden")
  assert_eq (pm_portal:eval (portal_no_appid, filter_node), Perm.INVALID, "missing app_id filter untouched")
  assert_eq (pm_portal:eval (portal_host_screencast, raw_node), Perm.INVALID,
    "host screencast portal raw untouched while hidden")
  assert_eq (pm_portal:eval (portal_host_screencast, filter_node), Perm.INVALID,
    "host screencast portal filter untouched")
  assert_eq (pm_portal:eval (portal_host_screencast, usb_node), Perm.INVALID,
    "host screencast portal USB camera untouched")
  assert_eq (pm_portal:eval (portal_host_screencast, screencast_node), Perm.INVALID,
    "host screencast portal screencast node untouched")
  assert_eq (pm_portal:eval (portal_host_no_roles, raw_node), Perm.INVALID,
    "host missing media_roles raw untouched while hidden")
  assert_eq (pm_portal:eval (portal_host_no_roles, filter_node), Perm.INVALID,
    "host missing media_roles filter untouched")
  assert_eq (pm_portal:eval (portal_screencast, raw_node), Perm.INVALID, "screencast portal raw untouched while hidden")
  assert_eq (pm_portal:eval (portal_screencast, filter_node), Perm.INVALID, "screencast portal filter untouched")
  assert_eq (pm_portal:eval (portal_screencast, screencast_node), Perm.INVALID,
    "screencast portal screencast node untouched")
  assert_eq (pm_portal:eval (portal_no_roles, raw_node), Perm.INVALID, "missing media_roles raw untouched while hidden")
  assert_eq (pm_portal:eval (portal_no_roles, filter_node), Perm.INVALID, "missing media_roles filter untouched")

  -- 4. Filter stops: raw restored for unrestricted + authorized portals, NEVER for denied portal
  prev_p, prev_d = pm_portal.update_count, pm_default.update_count
  nodes_om_ref:remove (filter_node)
  assert (pm_portal.update_count > prev_p and pm_default.update_count > prev_d, "both PMs refreshed on stop")
  assert_eq (pm_default:eval (unrestricted, raw_node), Perm.ALL, "unrestricted raw restored")
  assert_eq (pm_portal:eval (portal_host_firefox, raw_node), Perm.ALL, "host portal raw restored")
  assert_eq (pm_portal:eval (portal_sandboxed_allowed, raw_node), Perm.ALL, "allowed portal raw restored")
  assert_eq (pm_portal:eval (portal_sandboxed_denied, raw_node), Perm.NONE, "denied portal stays denied")

  -- 5. Filter restarts: raw hidden again, portal grant preserved
  nodes_om_ref:add (filter_node)
  local portal_host_late = make_client {
    ["pipewire.access"] = "portal",
    ["pipewire.access.portal.app_id"] = "",
    ["pipewire.access.portal.media_roles"] = "Camera",
    ["application.name"] = "Firefox",
  }
  assert_eq (run_select_access (portal_hook, portal_host_late, nil), pm_portal, "late host portal -> portal_pm")
  assert_eq (next (portal_host_late.perms), nil,
    "no client permissions set by the hook when Perm.INVALID leaves PW_ID_ANY untouched")
  assert_eq (pm_default:eval (unrestricted, raw_node), Perm.NONE, "unrestricted raw re-hidden")
  assert_eq (pm_portal:eval (portal_host_firefox, raw_node), Perm.NONE, "host portal raw re-hidden")
  assert_eq (pm_portal:eval (portal_sandboxed_allowed, filter_node), Perm.ALL, "allowed portal filter kept")
  assert_eq (pm_portal:eval (portal_sandboxed_denied, filter_node), Perm.NONE, "denied portal stays denied")

  -- 6. Live permission-store revocation & grant
  prev_p = pm_portal.update_count
  for _, fn in ipairs (pps_handlers ["changed"] or {}) do
    fn (pps_plugin_mock, "devices", "camera", false, {
      ["org.mozilla.firefox"] = { "no" },
      ["org.example.denied"] = { "yes" },
    })
  end
  assert (pm_portal.update_count > prev_p, "portal PM refreshed on permission-store change")
  assert_eq (pm_portal:eval (portal_sandboxed_allowed, filter_node), Perm.NONE, "revoked portal loses filter")
  assert_eq (pm_portal:eval (portal_sandboxed_denied, filter_node), Perm.ALL, "newly granted portal sees filter")
  assert_eq (pm_portal:eval (portal_sandboxed_denied, raw_node), Perm.NONE, "newly granted portal still hides raw")

  -- Unrelated permission-store table ignored
  prev_p = pm_portal.update_count
  for _, fn in ipairs (pps_handlers ["changed"] or {}) do
    fn (pps_plugin_mock, "notifications", "notification", false, {})
  end
  assert_eq (pm_portal.update_count, prev_p, "unrelated pps table ignored")
  assert_eq (pm_portal:eval (portal_sandboxed_denied, filter_node), Perm.ALL, "camera cache intact")

  -- 7. Portal client ungating
  local gated = make_client {
    ["pipewire.access"] = "portal",
    ["pipewire.access.portal.gated"] = "true",
    ["application.name"] = "Firefox",
  }
  for _, fn in ipairs (pm_portal.handlers ["client-properties-changed"] or {}) do
    fn (pm_portal, gated)
  end
  assert_eq (gated.perms [0], "rwx", "gated portal client ungated on core id 0")
end

-- ============================================================================
-- Suite 2: PermissionManager path without portal-permissionstore plugin
-- ============================================================================
do
  Perm = { NONE = 0, RX = 5, ALL = 510, INVALID = 0xffffffff }
  Features = { ALL = 1 }
  Log = {
    open_topic = function ()
      return { info = function () end, warning = function () end, debug = function () end }
    end,
  }
  function Constraint (t) return t end
  function Interest (t) return t end
  function EventInterest (t) return t end

  local object_managers = {}
  ObjectManager = make_om_factory (object_managers)
  Plugin = {
    find = function () return nil end,
  }

  local created_pms = {}
  PermissionManager = make_pm_factory (created_pms)

  function SimpleEventHook (spec)
    return { spec = spec, register = function () end }
  end

  dofile (script_path)

  local nodes_om_ref = object_managers [1]
  local pm_portal = created_pms [1]
  assert_eq (pm_portal.default_perm, Perm.INVALID, "no-pps portal_pm default is Perm.INVALID")

  local raw_node = make_node (10, 100, {
    ["node.name"] = "v4l2_input.platform-580000000.isp",
    ["media.class"] = "Video/Source",
    ["media.role"] = "Camera",
  })
  local filter_node = make_node (20, 200, {
    ["node.name"] = "aurora_camera_denoise.v4l2_input.platform-580000000.isp",
    ["media.class"] = "Video/Source",
    ["media.role"] = "Camera",
    ["aurora.camera-denoise"] = "output",
    ["aurora.camera-denoise.source"] = "v4l2_input.platform-580000000.isp",
  })
  local portal_cam = make_client {
    ["pipewire.access"] = "portal",
    ["pipewire.access.portal.app_id"] = "org.mozilla.firefox",
    ["pipewire.access.portal.media_roles"] = "Camera",
  }
  local portal_host_cam = make_client {
    ["pipewire.access"] = "portal",
    ["pipewire.access.portal.app_id"] = "",
    ["pipewire.access.portal.media_roles"] = "Camera",
  }
  local portal_host_screencast = make_client {
    ["pipewire.access"] = "portal",
    ["pipewire.access.portal.app_id"] = "",
    ["pipewire.access.portal.media_roles"] = "Screen",
  }
  local portal_screencast = make_client {
    ["pipewire.access"] = "portal",
    ["pipewire.access.portal.app_id"] = "org.mozilla.firefox",
    ["pipewire.access.portal.media_roles"] = "Screen",
  }
  local portal_daemon = make_client {
    ["pipewire.access"] = "portal",
    ["pipewire.access.portal.is_portal"] = "yes",
  }

  nodes_om_ref:add (raw_node)
  assert_eq (pm_portal:eval (portal_cam, raw_node), Perm.ALL, "no-pps camera client sees raw before filter")
  assert_eq (pm_portal:eval (portal_host_cam, raw_node), Perm.ALL, "no-pps host camera sees raw before filter")
  assert_eq (pm_portal:eval (portal_host_screencast, raw_node), Perm.INVALID,
    "no-pps host screencast stays Perm.INVALID")
  assert_eq (pm_portal:eval (portal_screencast, raw_node), Perm.INVALID, "no-pps screencast stays Perm.INVALID")
  assert_eq (pm_portal:eval (portal_daemon, raw_node), Perm.INVALID, "no-pps portal daemon stays Perm.INVALID")

  nodes_om_ref:add (filter_node)
  assert_eq (pm_portal:eval (portal_cam, raw_node), Perm.NONE, "no-pps camera client hides raw")
  assert_eq (pm_portal:eval (portal_cam, filter_node), Perm.ALL, "no-pps camera client sees filter")
  assert_eq (pm_portal:eval (portal_host_cam, raw_node), Perm.NONE, "no-pps host camera hides raw")
  assert_eq (pm_portal:eval (portal_host_cam, filter_node), Perm.ALL, "no-pps host camera sees filter")
  assert_eq (pm_portal:eval (portal_host_screencast, raw_node), Perm.INVALID,
    "no-pps host screencast raw untouched")
  assert_eq (pm_portal:eval (portal_host_screencast, filter_node), Perm.INVALID,
    "no-pps host screencast filter untouched")
  assert_eq (pm_portal:eval (portal_screencast, raw_node), Perm.INVALID, "no-pps screencast raw untouched")
  assert_eq (pm_portal:eval (portal_screencast, filter_node), Perm.INVALID, "no-pps screencast filter untouched")
  assert_eq (pm_portal:eval (portal_daemon, raw_node), Perm.INVALID, "no-pps portal daemon raw untouched")

  nodes_om_ref:remove (filter_node)
  assert_eq (pm_portal:eval (portal_cam, raw_node), Perm.ALL, "no-pps camera client restores raw on stop")
  assert_eq (pm_portal:eval (portal_host_cam, raw_node), Perm.ALL, "no-pps host camera restores raw on stop")
end

-- ============================================================================
-- Suite 3: WirePlumber 0.5.14-0.5.19 PermissionManager (Perm.INVALID == nil)
-- ============================================================================
do
  Perm = { NONE = 0, RX = 5, ALL = 510 }
  assert_eq (Perm.INVALID, nil, "WP 0.5.14-0.5.19 Perm.INVALID is nil")
  Features = { ALL = 1 }
  Log = {
    open_topic = function ()
      return { info = function () end, warning = function () end, debug = function () end }
    end,
  }
  function Constraint (t) return t end
  function Interest (t) return t end
  function EventInterest (t) return t end

  local object_managers = {}
  ObjectManager = make_om_factory (object_managers)

  local perm_store = {
    ["org.mozilla.firefox"] = { "yes" },
    ["org.example.denied"] = { "no" },
  }
  local pps_plugin_mock = {
    call = function (_, method, tbl, id)
      assert_eq (method, "lookup", "wp0515 pps method")
      assert_eq (tbl, "devices", "wp0515 pps table")
      assert_eq (id, "camera", "wp0515 pps id")
      return perm_store
    end,
    connect = function () end,
  }
  Plugin = {
    find = function (name)
      return name == "portal-permissionstore" and pps_plugin_mock or nil
    end,
  }

  local created_pms = {}
  PermissionManager = make_pm_factory (created_pms)

  local registered_hooks = {}
  function SimpleEventHook (spec)
    return {
      spec = spec,
      register = function () registered_hooks [spec.name] = spec end,
    }
  end

  -- Must load cleanly without raising on Perm.INVALID == nil
  dofile (script_path)

  assert_eq (#object_managers, 1, "wp0515 creates nodes_om")
  local nodes_om_ref = object_managers [1]
  assert (nodes_om_ref.activated, "wp0515 nodes_om activated")
  assert_eq (#created_pms, 2, "wp0515 creates portal_pm and default_pm")
  local pm_portal = created_pms [1]
  local pm_default = created_pms [2]
  assert (pm_portal.activated and pm_default.activated, "wp0515 both PMs activated")
  assert (registered_hooks ["client/aurora-portal-camera-access"] ~= nil, "wp0515 portal hook registered")
  assert (registered_hooks ["client/aurora-default-camera-access"] ~= nil, "wp0515 default hook registered")
  assert_eq (pm_portal.default_perm, Perm.ALL, "wp0515 portal_pm falls back to Perm.ALL")
  assert_eq (pm_default.default_perm, Perm.ALL, "wp0515 default_pm default is Perm.ALL")

  local raw_node = make_node (10, 100, {
    ["node.name"] = "v4l2_input.platform-580000000.isp",
    ["media.class"] = "Video/Source",
    ["media.role"] = "Camera",
  })
  local filter_node = make_node (20, 200, {
    ["node.name"] = "aurora_camera_denoise.v4l2_input.platform-580000000.isp",
    ["media.class"] = "Video/Source",
    ["media.role"] = "Camera",
    ["aurora.camera-denoise"] = "output",
    ["aurora.camera-denoise.source"] = "v4l2_input.platform-580000000.isp",
  })
  local unrestricted = make_client { ["pipewire.access"] = "unrestricted", ["application.name"] = "Snapshot" }
  local portal_host_cam = make_client {
    ["pipewire.access"] = "portal",
    ["pipewire.access.portal.app_id"] = "",
    ["pipewire.access.portal.media_roles"] = "Camera",
  }
  local portal_host_screencast = make_client {
    ["pipewire.access"] = "portal",
    ["pipewire.access.portal.app_id"] = "",
    ["pipewire.access.portal.media_roles"] = "Screen",
  }
  local portal_allowed = make_client {
    ["pipewire.access"] = "portal",
    ["pipewire.access.portal.app_id"] = "org.mozilla.firefox",
    ["pipewire.access.portal.media_roles"] = "Camera",
  }
  local portal_denied = make_client {
    ["pipewire.access"] = "portal",
    ["pipewire.access.portal.app_id"] = "org.example.denied",
    ["pipewire.access.portal.media_roles"] = "Camera",
  }
  local portal_daemon = make_client {
    ["pipewire.access"] = "portal",
    ["pipewire.access.portal.is_portal"] = "yes",
  }
  local portal_no_appid = make_client {
    ["pipewire.access"] = "portal",
    ["pipewire.access.portal.media_roles"] = "Camera",
  }
  local portal_no_roles = make_client {
    ["pipewire.access"] = "portal",
    ["pipewire.access.portal.app_id"] = "org.mozilla.firefox",
  }

  nodes_om_ref:add (raw_node)
  assert_eq (pm_portal:eval (portal_daemon, raw_node), Perm.ALL, "wp0515 portal daemon passthrough")
  assert_eq (pm_portal:eval (portal_no_appid, raw_node), Perm.ALL, "wp0515 missing app_id passthrough")
  assert_eq (pm_portal:eval (portal_host_screencast, raw_node), Perm.ALL, "wp0515 host screencast passthrough")
  assert_eq (pm_portal:eval (portal_no_roles, raw_node), Perm.ALL, "wp0515 missing roles passthrough")

  nodes_om_ref:add (filter_node)
  assert_eq (pm_default:eval (unrestricted, raw_node), Perm.NONE, "wp0515 unrestricted raw hidden")
  assert_eq (pm_default:eval (unrestricted, filter_node), Perm.ALL, "wp0515 unrestricted filter visible")
  assert_eq (pm_portal:eval (portal_host_cam, raw_node), Perm.NONE, "wp0515 host camera raw hidden")
  assert_eq (pm_portal:eval (portal_host_cam, filter_node), Perm.ALL, "wp0515 host camera filter visible")
  assert_eq (pm_portal:eval (portal_allowed, raw_node), Perm.NONE, "wp0515 allowed camera raw hidden")
  assert_eq (pm_portal:eval (portal_allowed, filter_node), Perm.ALL, "wp0515 allowed camera filter visible")
  assert_eq (pm_portal:eval (portal_denied, raw_node), Perm.NONE, "wp0515 denied camera raw hidden")
  assert_eq (pm_portal:eval (portal_denied, filter_node), Perm.NONE, "wp0515 denied camera filter hidden")
  assert_eq (pm_portal:eval (portal_host_screencast, raw_node), Perm.ALL,
    "wp0515 host screencast passthrough while hidden")
  assert_eq (pm_portal:eval (portal_daemon, raw_node), Perm.ALL,
    "wp0515 portal daemon passthrough while hidden")

  -- The Perm.ALL default would show the hidden raw node to a Camera portal
  -- client and remove it again in the same batch. The portal hook has to
  -- deny it on the client before it hands out portal_pm.
  local portal_hook = registered_hooks ["client/aurora-portal-camera-access"]
  for _, c in ipairs { portal_host_cam, portal_allowed, portal_denied } do
    assert_eq (c.perms [100], nil, "wp0515 raw untouched before select-access")
    assert_eq (run_select_access (portal_hook, c, nil), pm_portal, "wp0515 camera portal -> portal_pm")
    assert_eq (c.perms [100], "-", "wp0515 raw denied before portal_pm is attached")
    assert_eq (c.perms [200], nil, "wp0515 filter left to portal_pm")
  end
  -- Clients portal_pm passes through keep seeing the raw node
  for _, c in ipairs { portal_host_screencast, portal_no_appid, portal_no_roles } do
    assert_eq (run_select_access (portal_hook, c, nil), pm_portal, "wp0515 other portal -> portal_pm")
    assert_eq (c.perms [100], nil, "wp0515 raw not denied for a passthrough client")
  end
  assert_eq (run_select_access (portal_hook, portal_daemon, nil), nil, "wp0515 portal daemon untouched")
  assert_eq (portal_daemon.perms [100], nil, "wp0515 raw not denied for the portal daemon")
  -- A permission manager chosen by an earlier hook is left alone
  local portal_other_pm = make_client {
    ["pipewire.access"] = "portal",
    ["pipewire.access.portal.app_id"] = "",
    ["pipewire.access.portal.media_roles"] = "Camera",
  }
  local existing_pm = {}
  assert_eq (run_select_access (portal_hook, portal_other_pm, existing_pm), existing_pm,
    "wp0515 config PM preserved")
  assert_eq (portal_other_pm.perms [100], nil, "wp0515 raw not denied under another PM")
  -- With default permissions from a config rule, apply-access does not attach
  -- portal_pm, so a denial here would outlive the filter
  local portal_config_perms = make_client {
    ["pipewire.access"] = "portal",
    ["pipewire.access.portal.app_id"] = "",
    ["pipewire.access.portal.media_roles"] = "Camera",
  }
  run_select_access (portal_hook, portal_config_perms, nil, nil, "all")
  assert_eq (portal_config_perms.perms [100], nil,
    "wp0515 raw not denied under config default permissions")

  nodes_om_ref:remove (filter_node)
  assert_eq (pm_default:eval (unrestricted, raw_node), Perm.ALL, "wp0515 unrestricted raw restored")
  assert_eq (pm_portal:eval (portal_host_cam, raw_node), Perm.ALL, "wp0515 host camera raw restored")
  assert_eq (pm_portal:eval (portal_allowed, raw_node), Perm.ALL, "wp0515 allowed camera raw restored")
  assert_eq (pm_portal:eval (portal_denied, raw_node), Perm.NONE, "wp0515 denied camera stays denied")
  local portal_late_cam = make_client {
    ["pipewire.access"] = "portal",
    ["pipewire.access.portal.app_id"] = "",
    ["pipewire.access.portal.media_roles"] = "Camera",
  }
  assert_eq (run_select_access (portal_hook, portal_late_cam, nil), pm_portal, "wp0515 late camera portal -> portal_pm")
  assert_eq (portal_late_cam.perms [100], nil, "wp0515 raw not denied while no filter runs")
end

-- ============================================================================
-- Suite 4: Legacy WirePlumber fallback (PermissionManager == nil)
-- ============================================================================
do
  PermissionManager = nil
  SimpleEventHook = nil
  Plugin = nil
  local object_managers = {}
  ObjectManager = make_om_factory (object_managers)

  dofile (script_path)

  assert_eq (#object_managers, 2, "legacy path creates nodes_om and clients_om")
  local nodes_om_ref = object_managers [1]
  local clients_om_ref = object_managers [2]
  local c_unrest = make_client { ["pipewire.access"] = "unrestricted", ["application.name"] = "Snapshot" }
  local c_portal = make_client { ["pipewire.access"] = "portal", ["application.name"] = "Firefox" }
  clients_om_ref:add (c_unrest)
  clients_om_ref:add (c_portal)

  local raw_node = make_node (10, 100, { ["node.name"] = "v4l2_input.platform-580000000.isp" })
  local filter_node = make_node (20, 200, {
    ["node.name"] = "aurora_camera_denoise.v4l2_input.platform-580000000.isp",
    ["aurora.camera-denoise"] = "output",
    ["aurora.camera-denoise.source"] = "v4l2_input.platform-580000000.isp",
  })
  nodes_om_ref:add (raw_node)
  nodes_om_ref:add (filter_node)
  assert_eq (c_unrest.perms [100], "-", "legacy unrestricted hidden")
  assert_eq (c_portal.perms [100], nil, "legacy portal untouched")
  nodes_om_ref:remove (filter_node)
  assert_eq (c_unrest.perms [100], "rwxm", "legacy unrestricted restored")
  assert_eq (c_portal.perms [100], nil, "legacy portal still untouched")
end

print ("ALL PERMISSION-MANAGER + LEGACY CAMERA VISIBILITY TESTS PASSED")
