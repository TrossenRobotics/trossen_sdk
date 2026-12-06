/**
 * @file trossen_base_producer.cpp
 * @brief Implementation of TrossenBaseProducer.
 */

#include "trossen_sdk/hw/base/trossen_base_producer.hpp"

#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

#include "trossen_sdk/runtime/producer_registry.hpp"

namespace trossen::hw::base {

TrossenBaseProducer::TrossenBaseProducer(
  std::shared_ptr<hw::HardwareComponent> hardware,
  const nlohmann::json& config) {
  if (!hardware) {
    throw std::invalid_argument("TrossenBaseProducer: hardware component cannot be null");
  }

  component_ = std::dynamic_pointer_cast<TrossenBaseComponent>(hardware);
  if (!component_) {
    throw std::invalid_argument(
      "TrossenBaseProducer: hardware must be TrossenBaseComponent, got: " +
      hardware->get_type());
  }

  driver_ = component_->get_driver();
  if (!driver_) {
    throw std::invalid_argument(
      "TrossenBaseProducer: TrossenBaseComponent has null driver; configure it first");
  }

  cfg_.stream_id = config.value("stream_id", "base");
  cfg_.use_device_time = config.value("use_device_time", false);

  metadata_.type = "base";
  metadata_.id = cfg_.stream_id;
  metadata_.name = "Trossen Base Producer";
  metadata_.description =
    "Produces wheel odometry and lift velocity from the Rivet swerve base";
  metadata_.base_model = "Rivet";
}

void TrossenBaseProducer::poll(
  const std::function<void(std::shared_ptr<data::RecordBase>)>& emit) {
  if (!driver_ || !component_) return;

  // get_wheel_odometry() and get_lift_state() each return a copy taken under the
  // driver's own status mutex, so this thread can read them while the component
  // sends commands from other threads.
  const auto odometry = driver_->get_wheel_odometry();
  const auto lift = driver_->get_lift_state();

  data::Timestamp ts;
  ts.monotonic = data::now_mono();
  ts.realtime = data::now_real();
  // The driver maps the controller's sample time onto the host realtime clock from its
  // heartbeat round trips, in milliseconds, and reports 0 before the first heartbeat.
  if (cfg_.use_device_time && odometry.timestamp > 0) {
    ts.device =
      data::Timespec::from_ns(static_cast<uint64_t>(odometry.timestamp) * data::MS_TO_NS);
    ts.device_clock = data::DeviceClock::HostMapped;
  }

  auto rec = std::make_shared<data::Odometry2DRecord>();
  rec->ts = ts;
  rec->seq = seq_++;
  rec->id = cfg_.stream_id;

  // position is [x, y, yaw] (m, rad) and velocity [vx, vy, vyaw] (m/s, rad/s).
  rec->pose.x     = odometry.position[0];
  rec->pose.y     = odometry.position[1];
  rec->pose.theta = odometry.position[2];

  rec->twist.linear_x  = odometry.velocity[0];
  rec->twist.linear_y  = odometry.velocity[1];
  rec->twist.angular_z = odometry.velocity[2];
  rec->lift_velocity   = lift.velocity;

  // Every getter below returns a copy taken under the driver's status mutex, as the
  // two above do. A timestamp of 0 means the base has not published that state yet.
  auto host_ms = [](int64_t ms) {
    return data::Timespec::from_ns(static_cast<uint64_t>(ms) * data::MS_TO_NS);
  };
  if (lift.timestamp > 0) {
    rec->lift_position = static_cast<float>(lift.position);
    rec->lift_time = host_ms(lift.timestamp);
  }
  const auto fused = driver_->get_odometry();
  if (fused.timestamp > 0) {
    data::Odometry2DRecord::FusedOdometry out;
    out.time = host_ms(fused.timestamp);
    out.pose = {static_cast<float>(fused.position[0]), static_cast<float>(fused.position[1]),
                static_cast<float>(fused.position[2])};
    out.twist = {static_cast<float>(fused.velocity[0]), static_cast<float>(fused.velocity[1]),
                 static_cast<float>(fused.velocity[2])};
    out.acceleration_x = static_cast<float>(fused.acceleration[0]);
    out.acceleration_y = static_cast<float>(fused.acceleration[1]);
    rec->fused_odometry = out;
  }
  const auto wheel = driver_->get_wheel_state();
  if (wheel.timestamp > 0) {
    rec->wheels = data::Odometry2DRecord::Wheels{
      host_ms(wheel.timestamp),
      static_cast<float>(wheel.front_left_velocity),
      static_cast<float>(wheel.front_left_pivot_angle),
      static_cast<float>(wheel.front_right_velocity),
      static_cast<float>(wheel.front_right_pivot_angle),
      static_cast<float>(wheel.back_velocity),
      static_cast<float>(wheel.back_pivot_angle)};
  }
  const auto battery = driver_->get_battery_state();
  rec->battery = data::Odometry2DRecord::Battery{
    static_cast<float>(battery.voltage), static_cast<float>(battery.current),
    static_cast<float>(battery.percent), static_cast<float>(battery.temperature),
    battery.charging_state};
  const auto radio = driver_->get_radio_controller_state();
  rec->radio = data::Odometry2DRecord::Radio{
    static_cast<float>(radio.left_stick_x), static_cast<float>(radio.left_stick_y),
    static_cast<float>(radio.right_stick_x), static_cast<float>(radio.right_stick_y),
    static_cast<float>(radio.knob_a), static_cast<float>(radio.knob_b),
    radio.switch_a, radio.switch_b, radio.switch_c, radio.switch_d};
  const auto hub = driver_->get_power_hub_state();
  data::Odometry2DRecord::PowerHub power_hub{hub.connected, hub.state, hub.flags, {}};
  for (const auto& channel : hub.channels) {
    power_hub.channels.push_back({static_cast<float>(channel.current),
                                  static_cast<float>(channel.temperature),
                                  channel.state, channel.faults});
  }
  rec->power_hub = std::move(power_hub);

  emit(rec);
  stats_.produced++;
}

REGISTER_PRODUCER(TrossenBaseProducer, "trossen_base");

}  // namespace trossen::hw::base
