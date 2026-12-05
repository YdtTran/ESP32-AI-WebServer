# CoreIOT (ThingsBoard) automatic OTA handler for Tasmota ESP32-S3.
# Listens on v1/devices/me/attributes for fw_title / fw_version updates,
# downloads firmware.bin via OtaUrl + Upgrade 1, and reports fw_state.

import global
import json
import mqtt

class CoreIOTOTA
  static STATE_FILE = "coreiot_fw.json"
  var state
  var upgrading
  var subscribed

  def init()
    self.upgrading = false
    self.subscribed = false
    self.state = self.load_state()
    tasmota.add_rule("Mqtt#Connected", /-> self.on_connected())
    tasmota.set_timer(3000, /-> (mqtt.connected() ? self.on_connected() : nil))
    print("CoreIOTOTA: initialized, current=" + str(self.state.find("title", "")) + "@" + str(self.state.find("version", "")))
  end

  def load_state()
    try
      var f = open(self.STATE_FILE, "r")
      var data = json.load(f.read())
      f.close()
      if type(data) == 'instance'
        return data
      end
    except ..
    end
    return {"title": "", "version": ""}
  end

  def save_state()
    try
      var f = open(self.STATE_FILE, "w")
      f.write(json.dump(self.state))
      f.close()
    except .. as e, m
      print("CoreIOTOTA: save_state error:", e, m)
    end
  end

  def publish_telemetry(payload)
    if mqtt.connected()
      mqtt.publish("v1/devices/me/telemetry", json.dump(payload))
    end
  end

  def on_connected()
    if !self.subscribed
      mqtt.subscribe("v1/devices/me/attributes", /t, i, s, b -> self.on_attrs(s))
      mqtt.subscribe("v1/devices/me/attributes/response/+", /t, i, s, b -> self.on_attrs(s))
      self.subscribed = true
    end

    var pending_v = self.state.find("pending_version", "")
    if type(pending_v) == 'string' && size(pending_v) > 0
      var pending_t = self.state.find("pending_title", self.state.find("title", ""))
      self.state["title"] = pending_t
      self.state["version"] = pending_v
      self.state.remove("pending_title")
      self.state.remove("pending_version")
      self.save_state()
      print("CoreIOTOTA: promoted version to " + str(pending_t) + "@" + str(pending_v))
      self.publish_telemetry({
        "current_fw_title": pending_t,
        "current_fw_version": pending_v,
        "fw_state": "UPDATED"
      })
    end

    mqtt.publish("v1/devices/me/attributes/request/1", '{"sharedKeys":"fw_title,fw_version,fw_checksum,fw_size"}')
  end

  def on_attrs(payload_s)
    if self.upgrading return end
    var data = nil
    try
      data = json.load(payload_s)
    except ..
      return
    end
    if type(data) != 'instance' return end
    if data.contains("shared") && type(data["shared"]) == 'instance'
      data = data["shared"]
    end

    var fw_title = data.find("fw_title")
    var fw_version = data.find("fw_version")
    if type(fw_title) != 'string' || type(fw_version) != 'string' return end
    if size(fw_title) == 0 || size(fw_version) == 0 return end

    var cur_title = self.state.find("title", "")
    var cur_ver = self.state.find("version", "")
    if fw_title == cur_title && fw_version == cur_ver
      return
    end

    var host = tasmota.cmd("MqttHost").find("MqttHost", "")
    var token = tasmota.cmd("MqttUser").find("MqttUser", "")
    if size(host) == 0 || size(token) == 0
      print("CoreIOTOTA: missing MqttHost or MqttUser")
      return
    end

    self.upgrading = true
    self.state["pending_title"] = fw_title
    self.state["pending_version"] = fw_version
    self.save_state()

    var url = "http://" + host + "/api/v1/" + token + "/firmware?title=" + fw_title + "&version=" + fw_version
    print("CoreIOTOTA: new target " + fw_title + "@" + fw_version + " (current " + str(cur_title) + "@" + str(cur_ver) + ")")
    self.publish_telemetry({"fw_state": "DOWNLOADING"})
    tasmota.cmd("OtaUrl " + url)
    tasmota.set_timer(1500, /-> self.start_upgrade())
  end

  def start_upgrade()
    self.publish_telemetry({"fw_state": "UPDATING"})
    tasmota.cmd("Upgrade 1")
  end
end

global.coreiot_ota = CoreIOTOTA()
