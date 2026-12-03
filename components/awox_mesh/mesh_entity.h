#pragma once

#ifdef USE_ESP32

#include "esphome/core/defines.h"
#ifdef USE_BINARY_SENSOR
#include "esphome/components/binary_sensor/binary_sensor.h"
#endif

namespace esphome {
namespace awox_mesh {

class AwoxMesh;
class MeshDestination;

/// An ESPHome entity (light or switch) bound to one mesh device or group.
class MeshEntity {
 public:
  MeshEntity(AwoxMesh *mesh, int dest) : mesh_(mesh), dest_(dest) {}

  int get_dest() const { return this->dest_; }

  /// Called by the hub once the mesh has reported the device or group this entity controls.
  void set_destination(MeshDestination *destination) { this->destination_ = destination; }

  /// Publish the state last reported by the mesh on the entity, for every connected client.
  virtual void publish_mesh_state() = 0;

  /// True when power or voltage sensors are configured, so the hub polls the plug for them.
  virtual bool has_power_measurement() const { return false; }
  virtual void publish_power_measurement(float power, float voltage) {}

#ifdef USE_BINARY_SENSOR
  void set_online_sensor(binary_sensor::BinarySensor *sensor) { this->online_sensor_ = sensor; }
#endif
  void publish_online(bool online) {
#ifdef USE_BINARY_SENSOR
    if (this->online_sensor_ != nullptr)
      this->online_sensor_->publish_state(online);
#endif
  }

 protected:
  AwoxMesh *const mesh_;
  const int dest_;
  MeshDestination *destination_{nullptr};
#ifdef USE_BINARY_SENSOR
  binary_sensor::BinarySensor *online_sensor_{nullptr};
#endif
};

}  // namespace awox_mesh
}  // namespace esphome

#endif
