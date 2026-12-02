-- SPDX-License-Identifier: MIT
--
-- Hide the raw V4L2 camera source from desktop and browser clients while
-- aurora-camera-denoise publishes a filtered Video/Source for it.
--
-- Clients that enumerate PipeWire Video/Source nodes (GNOME Snapshot, Cheese,
-- browsers, xdg-desktop-portal) would otherwise list two cameras: the filtered
-- stream and the raw V4L2 node beside it. Strip permissions on the raw node for
-- every client except WirePlumber and aurora-camera-denoise itself, and restore
-- access for unrestricted clients if the filter goes away.

log = Log.open_topic ("s-node")

clients_om = ObjectManager {
  Interest { type = "client" }
}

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

local function is_allowed_client (client)
  local p = client.properties
  if p ["wireplumber.daemon"] then
    return true
  end
  if p ["application.name"] == "aurora-camera-denoise" and
      (p ["pipewire.access"] == "unrestricted" or
       p ["pipewire.access.effective"] == "unrestricted") then
    return true
  end
  return false
end

local function is_unrestricted (client)
  local p = client.properties
  return p ["pipewire.access"] == "unrestricted" or
      p ["pipewire.access.effective"] == "unrestricted"
end

local function set_hidden (raw_name, raw_id)
  if not raw_id then
    return
  end
  hidden_ids [raw_name] = raw_id
  log:info ("hiding raw camera node " .. raw_name .. " (" .. raw_id .. ") behind aurora-camera-denoise")
  for client in clients_om:iterate () do
    if not is_allowed_client (client) then
      client:update_permissions { [raw_id] = "-" }
    end
  end
end

local function clear_hidden (raw_name)
  local raw_id = hidden_ids [raw_name]
  hidden_ids [raw_name] = nil
  if not raw_id then
    return
  end
  log:info ("restoring raw camera node " .. raw_name .. " (" .. raw_id .. ")")
  for client in clients_om:iterate () do
    if not is_allowed_client (client) and is_unrestricted (client) then
      client:update_permissions { [raw_id] = "rwxm" }
    end
  end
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

nodes_om:connect ("object-added", function (_, node)
  local p = node.properties
  local src = source_of (p)
  if src then
    active_filters [src] = active_filters [src] or {}
    active_filters [src] [node.id] = true
    local raw_id = find_raw_id (src)
    if raw_id then
      set_hidden (src, raw_id)
    end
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

clients_om:connect ("object-added", function (_, client)
  if is_allowed_client (client) then
    return
  end
  for _, raw_id in pairs (hidden_ids) do
    client:update_permissions { [raw_id] = "-" }
  end
end)

clients_om:activate ()
nodes_om:activate ()
