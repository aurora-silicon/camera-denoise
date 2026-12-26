-- SPDX-License-Identifier: MIT
--
-- Hide the raw V4L2 camera source from desktop and browser clients while
-- aurora-camera-denoise publishes a filtered Video/Source for it.
--
-- On WirePlumber 0.5.14+ (PermissionManager API), both unrestricted desktop
-- clients and portal clients (such as browsers using the XDG camera portal)
-- are routed through PermissionManagers hooked into select-access. This
-- eliminates the startup race against apply-access.lua, hides the duplicate
-- raw source from portal browsers while the filter runs, and preserves portal
-- permission-store grants and denials across filter stops and restarts.
-- Older WirePlumber falls back to updating unrestricted clients directly.

log = Log.open_topic ("s-node")

nodes_om = ObjectManager {
  Interest {
    type = "node",
    Constraint { "media.class", "=", "Video/Source", type = "pw" },
  }
}

-- raw node.name -> { filter_id -> true }
active_filters = {}
-- raw node.name -> raw node bound-id (while hidden)
hidden_ids = {}

portal_pm = nil
default_pm = nil
clients_om = nil

local function is_raw_hidden (object)
  local p = object and object.properties or nil
  if not p or p ["aurora.camera-denoise"] then
    return false
  end
  local name = p ["node.name"]
  return name ~= nil and active_filters [name] ~= nil and next (active_filters [name]) ~= nil
end

local function is_exempt_client (p)
  return p ["wireplumber.daemon"] ~= nil and p ["wireplumber.daemon"] ~= false and
      p ["wireplumber.daemon"] ~= "false" or
      p ["application.name"] == "aurora-camera-denoise"
end

local function manages_raw_visibility (client)
  local p = client.properties
  local access = p ["pipewire.access.effective"] or p ["pipewire.access"]
  return (access == "unrestricted" or access == "default") and not is_exempt_client (p)
end

local function refresh_permission_managers ()
  if portal_pm ~= nil then
    portal_pm:update_permissions ()
  end
  if default_pm ~= nil then
    default_pm:update_permissions ()
  end
end

local function set_hidden (raw_name, raw_id)
  if raw_id then
    hidden_ids [raw_name] = raw_id
    log:info ("hiding raw camera node " .. raw_name .. " (" .. raw_id .. ") behind aurora-camera-denoise")
    if clients_om ~= nil then
      for client in clients_om:iterate () do
        if manages_raw_visibility (client) then
          client:update_permissions { [raw_id] = "-" }
        end
      end
    end
  end
  refresh_permission_managers ()
end

local function clear_hidden (raw_name)
  local raw_id = hidden_ids [raw_name]
  hidden_ids [raw_name] = nil
  if raw_id then
    log:info ("restoring raw camera node " .. raw_name .. " (" .. raw_id .. ")")
    if clients_om ~= nil then
      for client in clients_om:iterate () do
        if manages_raw_visibility (client) then
          client:update_permissions { [raw_id] = "rwxm" }
        end
      end
    end
  end
  refresh_permission_managers ()
end

local function find_raw_id (raw_name)
  for node in nodes_om:iterate () do
    if node.properties ["node.name"] == raw_name and
        not node.properties ["aurora.camera-denoise"] then
      return node ["bound-id"]
    end
  end
  return nil
end

local function source_of (p)
  if p ["aurora.camera-denoise"] ~= "output" then
    return nil
  end
  local src = p ["aurora.camera-denoise.source"]
  if src and src ~= "" then
    return src
  end
  local name = p ["node.name"]
  return name and name:match ("^aurora_camera_denoise%.(v4l2_input%..+)$") or nil
end

if PermissionManager ~= nil and SimpleEventHook ~= nil then
  local pps_plugin = Plugin ~= nil and Plugin.find ("portal-permissionstore") or nil
  local cached_camera_permissions = nil
  local camera_permissions_loaded = false

  local function has_permission (permissions, app_id, lookup)
    if permissions then
      for key, values in pairs (permissions) do
        if key == app_id then
          for _, v in pairs (values) do
            if v == lookup then
              return true
            end
          end
        end
      end
    end
    return false
  end

  local function has_camera_role (media_roles_str)
    for role in media_roles_str:gmatch ("[^,%s]+") do
      if role == "Camera" then
        return true
      end
    end
    return false
  end

  local function get_camera_permissions ()
    if not camera_permissions_loaded then
      cached_camera_permissions = pps_plugin:call ("lookup", "devices", "camera")
      camera_permissions_loaded = true
    end
    return cached_camera_permissions
  end

  local function resolved_access (client, effective_access)
    if effective_access ~= nil then
      return effective_access
    end
    local p = client.properties
    local access = p ["pipewire.access"]
    local client_access = p ["pipewire.client.access"]
    local flatpak = p ["pipewire.sec.flatpak"]
    if flatpak == true or flatpak == "true" then
      client_access = "flatpak"
    end
    if client_access == nil then
      return access
    elseif access == "unrestricted" or access == "default" then
      if client_access ~= "unrestricted" then
        return client_access
      end
    end
    return access
  end

  -- Leave PW_ID_ANY untouched when Perm.INVALID is available because the portal
  -- restricts default permissions on the remotes it hands to apps (mirroring
  -- WirePlumber's find-portal-access.lua). WirePlumber releases with
  -- PermissionManager before 0.5.20 (0.5.14-0.5.19) do not define
  -- Perm.INVALID (nil), where passing nil raises a Lua runtime error; fall
  -- back to Perm.ALL there.
  local portal_passthrough = Perm.INVALID or Perm.ALL
  -- With that fallback the permission manager sends PW_ID_ANY = all ahead of
  -- the per-object entries, and PipeWire applies them in order: the client
  -- is told about a hidden raw node and, in the same batch, that it is gone.
  -- libwebrtc (Firefox, Electron) crashes on that pair. PipeWire skips the
  -- globals that already have their own entry when it applies the default,
  -- so the portal hook below denies the hidden raw nodes first.
  local deny_raw_before_attach = Perm.INVALID == nil
  portal_pm = PermissionManager ()
  portal_pm:set_default_permissions (portal_passthrough)

  portal_pm:add_interest_match (
    function (_, client, object)
      if client:get_property ("pipewire.access.portal.is_portal") == "yes" then
        return portal_passthrough
      end

      local app_id = client:get_property ("pipewire.access.portal.app_id")
      if app_id == nil then
        return portal_passthrough
      end

      local media_roles = client:get_property ("pipewire.access.portal.media_roles")
      if media_roles == nil or not has_camera_role (media_roles) then
        return portal_passthrough
      end

      if is_raw_hidden (object) then
        return Perm.NONE
      end

      if app_id == "" or pps_plugin == nil then
        return Perm.ALL
      end

      local allowed = has_permission (get_camera_permissions (), app_id, "yes")
      return allowed and Perm.ALL or Perm.NONE
    end,
    Interest {
      type = "node",
      Constraint { "media.role", "=", "Camera" },
      Constraint { "media.class", "=", "Video/Source" },
    }
  )

  portal_pm:connect ("client-properties-changed", function (_, c)
    if c:get_property ("pipewire.access.portal.gated") == "true" then
      c:update_permissions { [0] = "rwx" }
      log:info (c, string.format (
          "Ungated portal client '%s' (via property change)",
          tostring (c:get_property ("application.name"))))
    end
  end)

  if pps_plugin ~= nil then
    pps_plugin:connect ("changed", function (_, table_name, id, _, permissions)
      if table_name == "devices" and id == "camera" then
        cached_camera_permissions = permissions
        camera_permissions_loaded = true
        portal_pm:update_permissions ()
      end
    end)
  end

  default_pm = PermissionManager ()
  default_pm:set_default_permissions (Perm.ALL)
  default_pm:add_interest_match (
    function (_, _, object)
      return is_raw_hidden (object) and Perm.NONE or Perm.ALL
    end,
    Interest {
      type = "node",
      Constraint { "media.class", "=", "Video/Source" },
    }
  )

  SimpleEventHook {
    name = "client/aurora-portal-camera-access",
    before = "client/find-portal-access",
    after = "client/find-config-access",
    interests = {
      EventInterest {
        Constraint { "event.type", "=", "select-access" },
      },
    },
    execute = function (event)
      if event:get_data ("permission-manager") ~= nil then
        return
      end
      local client = event:get_subject ()
      local p = client.properties
      if client:get_property ("pipewire.access") ~= "portal" then
        return
      end
      if client:get_property ("pipewire.access.portal.is_portal") == "yes" or
          is_exempt_client (p) then
        return
      end
      -- apply-access prefers default permissions set by a config rule and
      -- then never attaches portal_pm, so nothing would lift the denial.
      if deny_raw_before_attach and
          event:get_data ("default-permissions") == nil then
        -- Same conditions as the raw-node branch of the portal_pm match
        local media_roles = client:get_property ("pipewire.access.portal.media_roles")
        if client:get_property ("pipewire.access.portal.app_id") ~= nil and
            media_roles ~= nil and has_camera_role (media_roles) then
          for _, raw_id in pairs (hidden_ids) do
            client:update_permissions { [raw_id] = "-" }
          end
        end
      end
      log:info (client, string.format (
          "Using aurora portal camera PM for client '%s'",
          tostring (client:get_property ("application.name"))))
      event:set_data ("permission-manager", portal_pm)
    end,
  }:register ()

  SimpleEventHook {
    name = "client/aurora-default-camera-access",
    before = "client/find-default-access",
    after = {
      "client/find-config-access",
      "client/find-portal-access",
      "client/find-flatpak-access",
      "client/find-snap-access",
    },
    interests = {
      EventInterest {
        Constraint { "event.type", "=", "select-access" },
      },
    },
    execute = function (event)
      if event:get_data ("permission-manager") ~= nil then
        return
      end
      local client = event:get_subject ()
      local p = client.properties
      if is_exempt_client (p) then
        return
      end
      local access = resolved_access (client, event:get_data ("effective-access"))
      if access ~= "unrestricted" and access ~= "default" then
        return
      end
      log:info (client, string.format (
          "Using aurora default camera PM for client '%s'",
          tostring (client:get_property ("application.name"))))
      event:set_data ("permission-manager", default_pm)
    end,
  }:register ()

  portal_pm:activate (Features.ALL, function (_, e)
    if e then
      log:warning ("failed to activate aurora portal permission manager: " .. tostring (e))
    end
  end)

  default_pm:activate (Features.ALL, function (_, e)
    if e then
      log:warning ("failed to activate aurora default permission manager: " .. tostring (e))
    end
  end)
else
  clients_om = ObjectManager {
    Interest { type = "client" }
  }
  clients_om:connect ("object-added", function (_, client)
    if not manages_raw_visibility (client) then
      return
    end
    for _, raw_id in pairs (hidden_ids) do
      client:update_permissions { [raw_id] = "-" }
    end
  end)
  clients_om:activate ()
end

nodes_om:connect ("object-added", function (_, node)
  local p = node.properties
  local src = source_of (p)
  if src then
    active_filters [src] = active_filters [src] or {}
    active_filters [src] [node.id] = true
    set_hidden (src, find_raw_id (src))
    return
  end

  local name = p ["node.name"]
  if name and active_filters [name] and next (active_filters [name]) ~= nil then
    set_hidden (name, node ["bound-id"])
  end
end)

nodes_om:connect ("object-removed", function (_, node)
  local p = node.properties
  local src = source_of (p)
  if src and active_filters [src] then
    active_filters [src] [node.id] = nil
    if next (active_filters [src]) == nil then
      active_filters [src] = nil
      clear_hidden (src)
    end
    return
  end

  local name = p ["node.name"]
  if name and hidden_ids [name] == node ["bound-id"] then
    hidden_ids [name] = nil
  end
end)

nodes_om:activate ()
