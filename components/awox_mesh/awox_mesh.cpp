#ifdef USE_ESP32
#include <cstring>
#include <cstdio>
#include <algorithm>
#include <math.h>
#include "awox_mesh.h"

#include "esphome/core/log.h"
#ifdef USE_API
#include "esphome/components/api/api_server.h"
#endif

namespace esphome {
namespace awox_mesh {

static const char *const TAG = "awox.mesh";
static const int RSSI_NOT_AVAILABLE = -9999;
// Also the longest state Home Assistant accepts
static constexpr size_t ENTRY_BUFFER_SIZE = 256;
// Longest time a group keeps a commanded state while waiting for its members to report it
static constexpr uint32_t GROUP_COMMAND_HOLD_MS = 5000;
// Time after the last device came online before its status is asked again
static constexpr uint32_t STATUS_CHECK_AFTER_ONLINE_MS = 3000;

static bool id_in_vector(int mesh_id, const std::vector<int> &vector) {
  std::vector<int>::const_iterator position = std::find(vector.begin(), vector.end(), mesh_id);

  return position != vector.end();
}

static bool matching_mesh_ids(const std::vector<int> &vector1, const std::vector<int> &vector2) {
  std::vector<int> result;

  std::set_intersection(vector1.begin(), vector1.end(), vector2.begin(), vector2.end(), back_inserter(result));

  return result.size() > 0;
}

float AwoxMesh::get_setup_priority() const { return setup_priority::AFTER_CONNECTION; }

void AwoxMesh::register_connection(MeshConnection *connection) {
  ESP_LOGD(TAG, "register_connection");

  this->connections_.push_back(connection);

  connection->mesh_name = this->mesh_name;
  connection->mesh_password = this->mesh_password;
  connection->mesh_ = this;
  connection->set_command_max_age(this->command_max_age_);
  connection->set_pairing_timeout(this->pairing_timeout_);

  connection->set_disconnect_callback([this]() {
    ESP_LOGI(TAG, "disconnected");

    this->publish_connected();
  });
}

FoundDevice *AwoxMesh::add_to_found_devices(const esp32_ble_tracker::ESPBTDevice &device) {
  FoundDevice *found_device;

  auto found = std::find_if(this->found_devices_.begin(), this->found_devices_.end(), [device](const FoundDevice *_f) {
    return _f->device.address_uint64() == device.address_uint64();
  });

  char addr_buf[MAC_ADDRESS_PRETTY_BUFFER_SIZE];
  if (found != found_devices_.end()) {
    found_device = found_devices_.at(found - found_devices_.begin());
    ESP_LOGV(TAG, "Found existing device: %s", found_device->device.address_str_to(addr_buf));
  } else {
    ESP_LOGV(TAG, "Register device: %s", device.address_str_to(addr_buf));
    found_device = new FoundDevice();
    found_device->device = device;
    this->found_devices_.push_back(found_device);
  }

  found_device->rssi = device.get_rssi();
  found_device->last_detected = esphome::millis();

  this->set_rssi_for_devices_that_are_not_available();

  this->sort_devices();

  return found_device;
}

bool AwoxMesh::parse_device(const esp32_ble_tracker::ESPBTDevice &device) {
  char addr_buf[MAC_ADDRESS_PRETTY_BUFFER_SIZE];
  const char *addr_str = device.address_str_to(addr_buf);

  if (strncmp(addr_str, this->address_prefix.c_str(), this->address_prefix.size()) != 0) {
    ESP_LOGV(TAG, "Skipped device %s - %s. RSSI: %d, address_prefix mismatch", device.get_name().c_str(), addr_str,
             (int) device.get_rssi());
    return false;
  }

  if (!this->mac_addresses_allowed(device.address_uint64())) {
    ESP_LOGV(TAG, "Skipped device %s - %s. RSSI: %d, not in mac_addresses_allowed", device.get_name().c_str(), addr_str,
             (int) device.get_rssi());
    return false;
  }

  add_to_found_devices(device);

  ESP_LOGV(TAG, "Found Awox device %s - %s. RSSI: %d dB (total devices: %d)", device.get_name().c_str(), addr_str,
           (int) device.get_rssi(), this->found_devices_.size());

  return true;
}

void AwoxMesh::setup() {
  Component::setup();

  // A device without power since boot never reports, so it starts as offline
  for (MeshEntity *entity : this->entities_)
    entity->publish_online(false);

  this->set_interval("publish_connection", 5000, [this]() {
    this->publish_connected();
    this->publish_next_unconfigured();
  });

  this->set_interval("plug_power_measurement", 5000, [this]() {
    for (Device *device : this->mesh_devices_) {
      if (device->online && device->entity != nullptr && device->entity->has_power_measurement())
        this->request_power_measurement(device);
    }
  });
}

void AwoxMesh::dump_config() {
  ESP_LOGCONFIG(TAG, "AwoX mesh:\n  Version: %s\n  Mesh name: %s\n  Configured devices and groups: %u", this->version_,
                this->mesh_name.c_str(), (unsigned) this->entities_.size());
  for (Device *device : this->mesh_devices_) {
    if (device->identified && device->entity == nullptr)
      this->log_unconfigured_device(device);
  }
  for (Group *group : this->mesh_groups_) {
    if (group->identified && group->entity == nullptr)
      this->log_unconfigured_group(group);
  }
}

bool AwoxMesh::start_up_delay_done() {
  return esphome::millis() - this->start > 10000 && this->found_devices_.size() > 0;
}

void AwoxMesh::loop() {
  if (!ready_to_connect && this->start_up_delay_done()) {
    ready_to_connect = true;
  }

  if (!ready_to_connect) {
    return;
  }

  const uint32_t now = esphome::millis();

  if (this->status_check_pending_ && now - this->status_check_since_ >= STATUS_CHECK_AFTER_ONLINE_MS) {
    this->status_check_pending_ = false;
    ESP_LOGD(TAG, "Request status again, a device came online");
    this->request_status_from_other_connections(nullptr);
  }

  const uint32_t since_last_attempt = now - this->last_connection_attempt;

  if ((!this->has_active_connection && since_last_attempt > 5000) || since_last_attempt > 20000) {
    this->last_connection_attempt = now;

    this->disconnect_connections_with_overlapping_mesh_ids();

    for (auto *connection : this->connections_) {
      if (connection->get_address() == 0) {
        auto *found_device = this->next_to_connect();

        if (found_device == nullptr) {
          ESP_LOGD(TAG, "No devices found to connect to");
          break;
        }

        char addr_buf[MAC_ADDRESS_PRETTY_BUFFER_SIZE];
        if (found_device->connected) {
          ESP_LOGI(TAG, "Skipped to connect %s => rssi: %d already connected!!",
                   found_device->device.address_str_to(addr_buf), (int) found_device->rssi);
          break;
        }

        ESP_LOGI(TAG, "Try to connect %s => rssi: %d", found_device->device.address_str_to(addr_buf),
                 (int) found_device->rssi);

        connection->connect_to(found_device);

        // max 1 new connection per loop()
        break;
      }
    }
  }

  for (auto *device : this->mesh_devices_) {
    if ((!device->identified || !device->group_info_received) && device->device_info_requested > 0 &&
        esphome::millis() - device->device_info_requested > this->device_info_request_interval_ms) {
      ESP_LOGD(TAG, "Request info again for %u", device->mesh_id);
      this->request_device_info(device);
    }
  }

  for (Group *group : this->mesh_groups_) {
    if (!group->identified && group->product_id != 0) {
      group->identified = true;
      if (group->entity == nullptr)
        this->log_unconfigured_group(group);
    }
  }

  if (now - this->last_found_device_cleanup >= 20000) {
    this->set_rssi_for_devices_that_are_not_available();
  }
}

void AwoxMesh::disconnect_connections_with_overlapping_mesh_ids() {
  const int connections_count = this->connections_.size();
  for (int i = 0; i < connections_count; i++) {
    if (this->connections_[i]->get_address() == 0) {
      continue;
    }
    if (i - 1 >= 0 && this->connections_[i - 1]->connected()) {
      this->disconnect_connection_with_overlapping_mesh_ids(i - 1, i);
    }
    if (i + 1 < connections_count && this->connections_[i + 1]->connected()) {
      this->disconnect_connection_with_overlapping_mesh_ids(i + 1, i);
    }
  }
}

void AwoxMesh::disconnect_connection_with_overlapping_mesh_ids(const int a, const int b) {
  if (!matching_mesh_ids(this->connections_[a]->get_linked_mesh_ids(), this->connections_[b]->get_linked_mesh_ids())) {
    return;
  }
  if (this->connections_[a]->get_linked_mesh_ids().size() > this->connections_[b]->get_linked_mesh_ids().size()) {
    ESP_LOGI(TAG, "Disconnect connection %u [%s] due to overlapping mesh_id's with other connection", b,
             this->connections_[b]->address_str());
    this->connections_[b]->release_linked_mesh_ids(true);
    this->connections_[b]->disconnect();
  } else {
    ESP_LOGI(TAG, "Disconnect connection %u [%s] due to overlapping mesh_id's with other connection", a,
             this->connections_[a]->address_str());
    this->connections_[a]->release_linked_mesh_ids(true);
    this->connections_[a]->disconnect();
  }
}

void AwoxMesh::sort_devices() {
  std::stable_sort(this->found_devices_.begin(), this->found_devices_.end(),
                   [](FoundDevice *a, FoundDevice *b) { return a->rssi > b->rssi; });
}

bool AwoxMesh::is_address_in_use(uint64_t address) const {
  for (auto *connection : this->connections_) {
    if (connection->get_address() == address)
      return true;
  }
  return false;
}

FoundDevice *AwoxMesh::next_to_connect() {
  char addr_buf[MAC_ADDRESS_PRETTY_BUFFER_SIZE];
  for (auto *found_device : this->found_devices_) {
    if (found_device->mesh_id == 0) {
      Device *device = this->get_device(found_device->device.address_uint64());
      if (device != nullptr) {
        ESP_LOGD(TAG, "Set mesh_id %u for device %s", device->mesh_id, found_device->device.address_str_to(addr_buf));
        found_device->mesh_id = device->mesh_id;
      }
    }
  }

  ESP_LOGD(TAG, "Total devices: %d", this->found_devices_.size());
  for (auto *found_device : this->found_devices_) {
    ESP_LOGD(TAG, "Available device %s [%u] => rssi: %d", found_device->device.address_str_to(addr_buf),
             found_device->mesh_id, (int) found_device->rssi);
  }

  std::vector<int> linked_mesh_ids;
  for (auto *connection : this->connections_) {
    if (connection->connected()) {
      copy(connection->get_linked_mesh_ids().begin(), connection->get_linked_mesh_ids().end(),
           std::back_inserter(linked_mesh_ids));
    }
  }
  sort(linked_mesh_ids.begin(), linked_mesh_ids.end());
  linked_mesh_ids.erase(unique(linked_mesh_ids.begin(), linked_mesh_ids.end()), linked_mesh_ids.end());

  int known_mesh_devices = 0;
  int identified_mesh_devices = 0;
  for (auto *mesh_device : this->mesh_devices_) {
    known_mesh_devices++;
    if (mesh_device->product_id) {
      identified_mesh_devices++;
    }
  }

  ESP_LOGD(
      TAG,
      "Currently %d mesh devices reachable through active connections (%d currently known and %d fully recognized)",
      linked_mesh_ids.size(), known_mesh_devices, identified_mesh_devices);

  for (auto *found_device : this->found_devices_) {
    if (!found_device->connected && found_device->rssi >= this->minimum_rssi) {
      // A second connection to the same device would re-pair it and break the first connection's session key
      if (this->is_address_in_use(found_device->device.address_uint64())) {
        ESP_LOGD(TAG, "Device %s is already used by a connection, skipped",
                 found_device->device.address_str_to(addr_buf));
        continue;
      }
      // unknown mesh_id then the device is definitly not in reach of our current connection
      if (found_device->mesh_id == 0) {
        ESP_LOGD(TAG, "Try to connecty to device %s no mesh id known yet",
                 found_device->device.address_str_to(addr_buf));
        return found_device;
      }
      // No active connection for found device
      if (!id_in_vector(found_device->mesh_id, linked_mesh_ids)) {
        ESP_LOGD(TAG, "Try to connecty to device %s [%u] no active connection found for this device",
                 found_device->device.address_str_to(addr_buf), found_device->mesh_id);
        return found_device;
      }
    }
  }

  return nullptr;
}

void AwoxMesh::set_rssi_for_devices_that_are_not_available() {
  this->last_found_device_cleanup = esphome::millis();
  char addr_buf[MAC_ADDRESS_PRETTY_BUFFER_SIZE];
  for (auto *found_device : this->found_devices_) {
    if (found_device->rssi > RSSI_NOT_AVAILABLE &&
        this->last_found_device_cleanup - found_device->last_detected > 20000) {
      ESP_LOGD(TAG, "Clear RSSI for %s [%u] not found the last 20 seconds",
               found_device->device.address_str_to(addr_buf), found_device->mesh_id);
      found_device->rssi = RSSI_NOT_AVAILABLE;
    }
  }
}

bool AwoxMesh::mac_addresses_allowed(const uint64_t address) {
  if (this->allowed_mac_addresses_.size() == 0) {
    return true;
  }

  std::vector<uint64_t>::iterator position =
      std::find(this->allowed_mac_addresses_.begin(), this->allowed_mac_addresses_.end(), address);

  return position != this->allowed_mac_addresses_.end();
}

bool AwoxMesh::mesh_id_allowed(int mesh_id) {
  if (this->allowed_mesh_ids_.size() == 0) {
    return true;
  }

  std::vector<int>::iterator position =
      std::find(this->allowed_mesh_ids_.begin(), this->allowed_mesh_ids_.end(), mesh_id);

  return position != this->allowed_mesh_ids_.end();
}

Device *AwoxMesh::get_device(const uint64_t address) {
  auto found = std::find_if(this->mesh_devices_.begin(), this->mesh_devices_.end(),
                            [address](const Device *_f) { return _f->address_uint64() == address; });

  if (found != mesh_devices_.end()) {
    return mesh_devices_.at(found - mesh_devices_.begin());
  }

  return nullptr;
}

Device *AwoxMesh::get_device(int mesh_id) {
  auto found = std::find_if(this->mesh_devices_.begin(), this->mesh_devices_.end(),
                            [mesh_id](const Device *_f) { return _f->mesh_id == mesh_id; });

  if (found != mesh_devices_.end()) {
    Device *ptr = mesh_devices_.at(found - mesh_devices_.begin());
    ESP_LOGV(TAG, "Found existing mesh_id: %u, Number of found mesh devices = %d", ptr->mesh_id,
             this->mesh_devices_.size());
    return ptr;
  }

  if (!this->mesh_id_allowed(mesh_id)) {
    ESP_LOGV(TAG, "Mesh_id: %u ignored, not part of allowed_mesh_ids", mesh_id);
    return nullptr;
  }

  Device *device = new Device;
  device->mesh_id = mesh_id;
  this->bind_entity(device);
  this->mesh_devices_.push_back(device);

  ESP_LOGI(TAG, "Added mesh_id: %d, Number of found mesh devices = %d", device->mesh_id, this->mesh_devices_.size());

  this->request_device_info(device);

  return device;
}

Group *AwoxMesh::get_group(int dest, Device *device) {
  ESP_LOGVV(TAG, "get group_id: %d", dest);

  auto found = std::find_if(this->mesh_groups_.begin(), this->mesh_groups_.end(),
                            [dest](const Group *_f) { return _f->group_id == dest; });

  if (found != mesh_groups_.end()) {
    Group *group = mesh_groups_.at(found - mesh_groups_.begin());
    ESP_LOGD(TAG, "Found existing group_id: %d, Number of found mesh groups = %d", group->group_id,
             this->mesh_groups_.size());

    group->add_device(device);
    device->add_group(group);

    this->sync_and_publish_group_state(group);
    return group;
  }

  Group *group = new Group;
  group->group_id = dest;
  group->product_id = device->product_id;
  this->bind_entity(group);

  group->add_device(device);
  device->add_group(group);

  this->mesh_groups_.push_back(group);

  ESP_LOGI(TAG, "Added group_id: %d, Number of found mesh groups = %d", dest, this->mesh_groups_.size());

  this->sync_and_publish_group_state(group);

  return group;
}

void AwoxMesh::publish_connected() {
  this->has_active_connection = false;
  int active_connections = 0;
  int online_devices = 0;

  std::vector<int> linked_mesh_ids;
  for (auto *connection : this->connections_) {
    if (connection->connected()) {
      active_connections++;
      this->has_active_connection = true;
      copy(connection->get_linked_mesh_ids().begin(), connection->get_linked_mesh_ids().end(),
           std::back_inserter(linked_mesh_ids));
    }
  }
  sort(linked_mesh_ids.begin(), linked_mesh_ids.end());
  linked_mesh_ids.erase(unique(linked_mesh_ids.begin(), linked_mesh_ids.end()), linked_mesh_ids.end());
  online_devices = linked_mesh_ids.size();

#ifdef USE_SENSOR
  if (this->active_connections_sensor_ != nullptr &&
      (!this->active_connections_sensor_->has_state() ||
       this->active_connections_sensor_->get_raw_state() != active_connections)) {
    this->active_connections_sensor_->publish_state(active_connections);
  }
  if (this->online_devices_sensor_ != nullptr &&
      (!this->online_devices_sensor_->has_state() || this->online_devices_sensor_->get_raw_state() != online_devices)) {
    this->online_devices_sensor_->publish_state(online_devices);
  }
  const int unconfigured = this->count_unconfigured();
  if (this->unconfigured_devices_sensor_ != nullptr &&
      (!this->unconfigured_devices_sensor_->has_state() ||
       this->unconfigured_devices_sensor_->get_raw_state() != unconfigured)) {
    this->unconfigured_devices_sensor_->publish_state(unconfigured);
  }
#endif
}

bool AwoxMesh::linked_by_other_connection(int mesh_id, const MeshConnection *exclude) {
  for (auto *connection : this->connections_) {
    if (connection != exclude && connection->connected() && connection->mesh_paired_ &&
        connection->mesh_id_linked(mesh_id))
      return true;
  }
  return false;
}

void AwoxMesh::request_status_from_other_connections(const MeshConnection *exclude) {
  for (auto *connection : this->connections_) {
    if (connection != exclude && connection->mesh_paired_)
      connection->status_wanted_ = true;
  }
}

void AwoxMesh::on_availability_changed(Device *device) {
  ESP_LOGI(TAG, "Device %d is %s", device->mesh_id, device->online ? "online" : "offline");
  if (device->online && device->entity != nullptr) {
    this->status_check_pending_ = true;
    this->status_check_since_ = esphome::millis();
  }
  if (device->entity != nullptr)
    device->entity->publish_online(device->online);
}

void AwoxMesh::bind_entity(MeshDestination *destination) {
  const int dest = destination->dest();
  for (MeshEntity *entity : this->entities_) {
    if (entity->get_dest() == dest) {
      destination->entity = entity;
      entity->set_destination(destination);
      return;
    }
  }
}

int AwoxMesh::count_unconfigured() {
  int count = 0;
  for (Device *device : this->mesh_devices_) {
    if (device->identified && device->entity == nullptr)
      count++;
  }
  for (Group *group : this->mesh_groups_) {
    if (group->identified && group->entity == nullptr)
      count++;
  }
  return count;
}

// One line of YAML flow style, so it can be copied from the Home Assistant state as is.
// The type is left empty on purpose: look up the product id in the README or use the helper page.
static void format_device_entry(char *buffer, size_t size, Device *device) {
  snprintf(buffer, size, "- {mesh_id: %d, name: \"Device %d\", type: }  # product 0x%02X, mac %s", device->mesh_id,
           device->mesh_id, device->product_id, device->address_str().c_str());
}

static void format_group_entry(char *buffer, size_t size, Group *group) {
  snprintf(buffer, size, "- {group_id: %d, name: \"Group %d\", type: }  # product 0x%02X", group->group_id,
           group->group_id, group->product_id);
}

void AwoxMesh::log_unconfigured_device(Device *device) {
  char entry[ENTRY_BUFFER_SIZE];
  format_device_entry(entry, sizeof(entry), device);
  ESP_LOGI(TAG, "Mesh device %d is not configured. Add it to awox_mesh -> devices:\n  %s", device->mesh_id, entry);
  this->publish_unconfigured(entry);
}

void AwoxMesh::log_unconfigured_group(Group *group) {
  char entry[ENTRY_BUFFER_SIZE];
  format_group_entry(entry, sizeof(entry), group);
  ESP_LOGI(TAG, "Mesh group %d is not configured. Add it to awox_mesh -> groups:\n  %s", group->group_id, entry);
  this->publish_unconfigured(entry);
}

bool AwoxMesh::can_publish_unconfigured() {
#ifdef USE_TEXT_SENSOR
  if (this->last_unconfigured_sensor_ == nullptr)
    return false;
#ifdef USE_API
  // Home Assistant only keeps states it received, so wait until it listens
  if (api::global_api_server == nullptr || !api::global_api_server->is_connected_with_state_subscription())
    return false;
#endif
  return true;
#else
  return false;
#endif
}

void AwoxMesh::publish_unconfigured(const char *entry) {
#ifdef USE_TEXT_SENSOR
  if (this->can_publish_unconfigured())
    this->last_unconfigured_sensor_->publish_state(entry);
#endif
}

void AwoxMesh::publish_next_unconfigured() {
#ifdef USE_TEXT_SENSOR
  if (!this->can_publish_unconfigured()) {
    // Go through the whole list again once Home Assistant (re)connects
    this->unconfigured_round_index_ = 0;
    return;
  }

  // Publish the next one each status update, so each entry gets its own place in the history
  int index = 0;
  char entry[ENTRY_BUFFER_SIZE];
  for (Device *device : this->mesh_devices_) {
    if (device->identified && device->entity == nullptr && index++ == this->unconfigured_round_index_) {
      format_device_entry(entry, sizeof(entry), device);
      this->last_unconfigured_sensor_->publish_state(entry);
      this->unconfigured_round_index_++;
      return;
    }
  }
  for (Group *group : this->mesh_groups_) {
    if (group->identified && group->entity == nullptr && index++ == this->unconfigured_round_index_) {
      format_group_entry(entry, sizeof(entry), group);
      this->last_unconfigured_sensor_->publish_state(entry);
      this->unconfigured_round_index_++;
      return;
    }
  }
#endif
}

void AwoxMesh::sync_and_publish_group_state(Group *group) {
  bool online = false;
  bool state = false;

  bool first_device = true;
  bool all_devices_same_state = false;

  bool color_mode = false;
  bool sequence_mode = false;
  bool candle_mode = false;
  unsigned char white_brightness = 0;
  unsigned char temperature = 0;
  unsigned char color_brightness = 0;
  unsigned char R = 0;
  unsigned char G = 0;
  unsigned char B = 0;

  ESP_LOGV(TAG, "Sync %s", group->state_as_string().c_str());

  for (Device *device : group->get_devices()) {
    if (group->product_id == 0 && device->identified) {
      group->product_id = device->product_id;
    }
    if (device->online) {
      online = true;
    }
    if (device->state) {
      state = true;
    }

    ESP_LOGV(TAG, "Sync group state, %s", device->state_as_string().c_str());
    if (first_device) {
      first_device = false;
      all_devices_same_state = true;
      color_mode = device->color_mode;
      sequence_mode = device->sequence_mode;
      candle_mode = device->candle_mode;
      white_brightness = device->white_brightness;
      temperature = device->temperature;
      color_brightness = device->color_brightness;
      R = device->R;
      G = device->G;
      B = device->B;
    } else {
      if (color_mode != device->color_mode) {
        all_devices_same_state = false;
      }
      if (sequence_mode != device->sequence_mode) {
        all_devices_same_state = false;
      }
      if (candle_mode != device->candle_mode) {
        all_devices_same_state = false;
      }
      if (color_mode) {
        if (color_brightness != device->color_brightness) {
          all_devices_same_state = false;
        }
        if (R != device->R) {
          all_devices_same_state = false;
        }
        if (G != device->G) {
          all_devices_same_state = false;
        }
        if (B != device->B) {
          all_devices_same_state = false;
        }
      } else {
        if (white_brightness != device->white_brightness) {
          all_devices_same_state = false;
        }
        if (temperature != device->temperature) {
          all_devices_same_state = false;
        }
      }
    }
    if (online && state && !all_devices_same_state) {
      break;
    }
  }

  group->online = online;

  if (group->command_pending) {
    bool members_agree = state == group->state;
    if (members_agree && state && all_devices_same_state) {
      members_agree = color_mode == group->color_mode && sequence_mode == group->sequence_mode &&
                      candle_mode == group->candle_mode;
      if (members_agree && color_mode) {
        members_agree = color_brightness == group->color_brightness && R == group->R && G == group->G && B == group->B;
      } else if (members_agree) {
        members_agree = white_brightness == group->white_brightness && temperature == group->temperature;
      }
    }

    if (members_agree || millis() - group->command_time >= GROUP_COMMAND_HOLD_MS) {
      group->command_pending = false;
    } else {
      ESP_LOGV(TAG, "Group %d: members have not all applied the last command yet", group->group_id);
      this->publish_state(group);
      return;
    }
  }

  group->state = state;

  if (all_devices_same_state) {
    group->color_mode = color_mode;
    group->sequence_mode = sequence_mode;
    group->candle_mode = candle_mode;
    group->white_brightness = white_brightness;
    group->temperature = temperature;
    group->color_brightness = color_brightness;
    group->R = R;
    group->G = G;
    group->B = B;
    ESP_LOGD(TAG, "Sync group state, %s", group->state_as_string().c_str());
  } else {
    ESP_LOGV(TAG, "No sync of group state, %s", group->state_as_string().c_str());
  }

  this->publish_state(group);
}

void AwoxMesh::publish_state(MeshDestination *mesh_destination) {
  ESP_LOGV(TAG, "Publish: %s", mesh_destination->state_as_string().c_str());
  if (mesh_destination->entity != nullptr)
    mesh_destination->entity->publish_mesh_state();

  for (Group *group : mesh_destination->get_groups()) {
    this->sync_and_publish_group_state(group);
  }
}

void AwoxMesh::on_device_identified(Device *device) {
  if (device->identified) {
    return;
  }

  if (!device->address_set()) {
    ESP_LOGW(TAG, "[%d] Mac address not known yet", device->mesh_id);
    return;
  }

  device->identified = true;

  if (device->entity == nullptr)
    this->log_unconfigured_device(device);
}

void AwoxMesh::call_connection(int dest, std::function<void(MeshConnection *)> &&callback) {
  ESP_LOGD(TAG, "Call connection for %d", dest);
  for (auto *connection : this->connections_) {
    if (connection->get_address() > 0 && connection->mesh_id_linked(dest)) {
      ESP_LOGD(TAG, "Found %s as connection", connection->address_str());
      callback(connection);

      // for now we stop on first
      return;
    }
  }

  ESP_LOGI(TAG, "No active connection for %d, we trigger message on all could be also a group", dest);
  for (auto *connection : this->connections_) {
    if (connection->connected()) {
      callback(connection);
    }
  }
}

void AwoxMesh::request_device_info(Device *device) {
  this->call_connection(device->mesh_id, [device](MeshConnection *connection) {
    device->device_info_requested = esphome::millis();
    connection->request_device_info(device);
    connection->request_group_info(device);
    // connection->request_device_version(device->mesh_id);
  });
}

void AwoxMesh::request_power_measurement(Device *device) {
  this->call_connection(device->mesh_id, [device](MeshConnection *connection) {
    connection->request_power_measurement(device->mesh_id);
  });
}

void AwoxMesh::publish_power_measurement(Device *device) {
  if (device->entity != nullptr)
    device->entity->publish_power_measurement(device->power, device->voltage);
}

void AwoxMesh::set_power(int dest, bool state) {
  this->call_connection(dest, [dest, state](MeshConnection *connection) { connection->set_power(dest, state); });
}

void AwoxMesh::set_color(int dest, int red, int green, int blue) {
  this->call_connection(
      dest, [dest, red, green, blue](MeshConnection *connection) { connection->set_color(dest, red, green, blue); });
}

void AwoxMesh::set_color_brightness(int dest, int brightness) {
  this->call_connection(
      dest, [dest, brightness](MeshConnection *connection) { connection->set_color_brightness(dest, brightness); });
}

void AwoxMesh::set_white_brightness(int dest, int brightness) {
  this->call_connection(
      dest, [dest, brightness](MeshConnection *connection) { connection->set_white_brightness(dest, brightness); });
}

void AwoxMesh::set_white_temperature(int dest, int temp) {
  this->call_connection(dest,
                        [dest, temp](MeshConnection *connection) { connection->set_white_temperature(dest, temp); });
}

void AwoxMesh::set_sequence(int dest, int preset) {
  this->call_connection(dest, [dest, preset](MeshConnection *connection) { connection->set_sequence(dest, preset); });
}

void AwoxMesh::set_candle_mode(int dest) {
  this->call_connection(dest, [dest](MeshConnection *connection) { connection->set_candle_mode(dest); });
}

void AwoxMesh::set_sequence_fade_duration(int dest, int duration) {
  this->call_connection(
      dest, [dest, duration](MeshConnection *connection) { connection->set_sequence_fade_duration(dest, duration); });
}

void AwoxMesh::set_sequence_color_duration(int dest, int duration) {
  this->call_connection(
      dest, [dest, duration](MeshConnection *connection) { connection->set_sequence_color_duration(dest, duration); });
}

void AwoxMesh::request_status_update(int dest) {
  this->call_connection(dest, [dest](MeshConnection *connection) { connection->request_status_update(dest); });
}

}  // namespace awox_mesh
}  // namespace esphome

#endif
