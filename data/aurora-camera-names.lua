-- SPDX-License-Identifier: MIT
--
-- Keep Apple ISP V4L2 camera descriptions free of WirePlumber's " (V4L2)"
-- suffix so pickers show the exact macOS camera name (e.g. "FaceTime HD Camera"
-- or "12MP Center Stage Camera") even when aurora-camera-denoise is not active.

SimpleEventHook {
  name = "monitor/v4l2/aurora-camera-names",
  after = "monitor/v4l2/name-node",
  before = "monitor/v4l2/create-node",
  interests = {
    EventInterest {
      Constraint { "event.type", "=", "create-v4l2-device-node" },
    },
  },
  execute = function (event)
    local properties = event:get_data ("node-properties")
    local parent = event:get_subject ()
    local dev_props = parent and parent.properties or nil
    if not properties or not dev_props then
      return
    end
    if dev_props ["api.v4l2.cap.driver"] ~= "apple-isp" then
      return
    end
    local nick = properties ["node.nick"]
    if nick and nick ~= "" then
      properties ["node.description"] = nick
      event:set_data ("node-properties", properties)
    end
  end
}:register ()
