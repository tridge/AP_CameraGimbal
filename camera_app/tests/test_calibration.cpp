#include "camera_app/calibration.h"
#include "camera_app/misb.h"
#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

static std::vector<double> numbers(const std::string &json, const char *key, unsigned count)
{
    size_t offset = json.find(std::string("\"") + key + "\"");
    assert(offset != std::string::npos);
    const char *p = json.c_str() + json.find(':', offset) + 1;
    std::vector<double> result;
    while (result.size() < count) {
        p += strspn(p, " [,\n\t]");
        char *end;
        result.push_back(strtod(p, &end));
        assert(end != p);
        p = end;
    }
    return result;
}

static void close_angle(double a, double b) { assert(fabs(remainder(a - b, 2 * M_PI)) < 2e-6); }

int main(int argc, char **argv)
{
    assert(argc == 2);
    std::ifstream file(argv[1]);
    std::string json{std::istreambuf_iterator<char>(file), {}};
    auto vehicle = numbers(json, "vehicle_rpy_deg", 3),
         gimbal = numbers(json, "gimbal_level_rp_vehicle_yaw_deg", 3);
    auto trim = numbers(json, "trim_frd_deg", 3),
         matrix = numbers(json, "corrected_ned_from_frd", 9);
    auto angles = numbers(json, "corrected_level_rp_vehicle_yaw_deg", 3),
         misb = numbers(json, "misb_relative_az_el_roll_deg", 3);
    const double rad = M_PI / 180;
    ca_config config{};
    for (auto &lens : config.calibration)
        lens.focal = 10000;
    ca_metadata_set_gimbal_attitude(gimbal[0] * rad, gimbal[1] * rad, gimbal[2] * rad);
    ca_calibration_reload(config);
    ca_metadata raw;
    ca_metadata_snapshot(&raw);
    auto sample = ca_optics_sample(CA_CAL_WIDE, 60, 0);
    assert(sample.have_pose && !sample.have_earth_rotation && !sample.history_fallback);
    assert(!memcmp(&sample.pose.gimbal_roll_rad, &raw.gimbal_roll_rad, 3 * sizeof(float)));
    auto &lens = config.calibration[CA_CAL_WIDE];
    lens = {int(trim[0] * 100), int(trim[1] * 100), int(trim[2] * 100), 10000, 123};
    raw.gimbal_yaw_rate_rad_s = 0.25f;
    raw.gimbal_pitch_rate_rad_s = -0.5f;
    assert(ca_optics_from_pose(CA_CAL_WIDE, 60, raw).pose.gimbal_yaw_rate_rad_s == 0.25f);
    ca_calibration_reload(config);
    const auto trimmed = ca_optics_from_pose(CA_CAL_WIDE, 60, raw);
    assert(std::isnan(trimmed.pose.gimbal_yaw_rate_rad_s) && std::isnan(trimmed.pose.gimbal_pitch_rate_rad_s));
    sample = ca_optics_sample(CA_CAL_WIDE, 60, 1);
    assert(sample.history_fallback && !sample.have_earth_rotation);
    close_angle(sample.pose.gimbal_yaw_rad, angles[2] * rad);
    ca_metadata_set_vehicle_attitude(vehicle[0] * rad, vehicle[1] * rad, vehicle[2] * rad);
    ca_metadata_record_sample(10000);
    sample = ca_optics_sample(CA_CAL_WIDE, 60, 10000);
    assert(sample.have_earth_rotation && !sample.history_fallback && sample.cal_id == 123);
    // Serialize a captured sample after switching back to identity.
    ca_config identity = config;
    identity.calibration[CA_CAL_WIDE] = {0, 0, 0, 10000, 0};
    ca_calibration_reload(identity);
    auto untrimmed = ca_optics_sample(CA_CAL_WIDE, 60, 10000);
    const timespec utc{123, 0};
    for (auto frame : {untrimmed, sample}) {
        frame.pose.have_position = true; // Required by the recorded-file extractor.
        uint8_t packet[CA_MISB_KLV_MAX];
        size_t size = ca_misb_klv(&frame.pose, &utc, 640, 480, packet, sizeof(packet));
        assert(size > 0);
        for (size_t i = 0; i < size; i++)
            printf("%02x", packet[i]);
        puts("");
    }
    ca_calibration_reload(config);
    ca_rotation::Matrix platform, relative;
    ca_rotation::rotation(vehicle[0] * rad, vehicle[1] * rad, vehicle[2] * rad, platform);
    ca_rotation::relative(platform, sample.R, relative);
    double r, p, y;
    ca_rotation::euler(relative, r, p, y);
    close_angle(y, misb[0] * rad);
    close_angle(p, misb[1] * rad);
    close_angle(r, misb[2] * rad);
    close_angle(sample.pose.gimbal_roll_rad, angles[0] * rad);
    close_angle(sample.pose.gimbal_pitch_rad, angles[1] * rad);
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            assert(fabs(sample.R[i][j] - matrix[i * 3 + j]) < 2e-6);
    // A yaw-locked camera keeps the same world rotation as the vehicle turns.
    ca_metadata_set_vehicle_attitude(vehicle[0] * rad, vehicle[1] * rad, (vehicle[2] + 45) * rad);
    ca_metadata_set_gimbal_attitude(gimbal[0] * rad, gimbal[1] * rad, (gimbal[2] - 45) * rad);
    ca_metadata_record_sample(10100);
    auto locked = ca_optics_sample(CA_CAL_WIDE, 60, 10050);
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            assert(fabs(locked.R[i][j] - sample.R[i][j]) < 2e-6);
    close_angle(locked.pose.gimbal_yaw_rad, (angles[2] - 22.5) * rad);
    for (double pitch : {-M_PI / 2, -M_PI / 2 + 1e-9, 0.0}) {
        ca_rotation::Matrix m, roundtrip;
        ca_rotation::rotation(M_PI, pitch, 2.1, m);
        ca_rotation::euler(m, r, p, y);
        ca_rotation::rotation(r, p, y, roundtrip);
        double q[4];
        ca_rotation::quaternion(m, q);
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) {
                assert(fabs(m[i][j] - roundtrip[i][j]) < 2e-8);
                double product = 2 * q[i + 1] * q[j + 1];
                if (i == j)
                    product += 2 * q[0] * q[0] - 1;
                else
                    product += 2 * q[0] * q[4 - i - j] * ((i + 1) % 3 == j ? -1 : 1);
                assert(fabs(product - m[i][j]) < 1e-9);
            }
    }
    double nominal = numbers(json, "nominal_hfov_deg", 1)[0],
           scale = numbers(json, "focal_scale", 1)[0];
    double field = numbers(json, "true_hfov_deg", 1)[0];
    assert(fabs(ca_correct_hfov(nominal, lround(scale * 10000)) - field) < 0.002);
    auto left = numbers(json, "left_centre_xy", 2), right = numbers(json, "right_centre_xy", 2);
    double width = right[0] - left[0], focal = numbers(json, "focal_px", 1)[0];
    assert(fabs(2 * atan(width / (2 * focal)) / rad - field) < 1e-9);
    assert(fabs(ca_correct_hfov(60, 10500, 2) - 2 * atan(tan(30 * rad) / 2.1) / rad) < 1e-5);
    assert(ca_correct_hfov(0, 10000) == 0 && !ca_optics_sample(CA_CAL_NONE, 60, 0).have_pose);
    // An upside-down image reverses the world direction of a local rightward trim.
    ca_metadata_set_vehicle_attitude(0, 0, 0);
    ca_metadata_set_gimbal_attitude(M_PI, 0, 0);
    auto rotated = config;
    rotated.calibration[CA_CAL_WIDE] = {0, 0, 500, 10000, 0};
    ca_calibration_reload(rotated);
    auto flipped = ca_optics_sample(CA_CAL_WIDE, 60, 0);
    close_angle(atan2(flipped.R[1][0], flipped.R[0][0]), -5 * rad);
    ca_calibration_reload(config);
    auto other = config;
    other.calibration[CA_CAL_WIDE] = {-200, 100, -50, 10400, 456};
    std::atomic<bool> done{false};
    std::thread writer([&] {
        for (unsigned i = 0; i < 5000; i++)
            ca_calibration_reload(i % 2 ? config : other);
        done = true;
    });
    do {
        auto s = ca_optics_sample(CA_CAL_WIDE, 60, 0);
        assert((s.cal_id == 123 && s.trim_cd[0] == 300 && s.focal_e4 == 10000) ||
               (s.cal_id == 456 && s.trim_cd[0] == -200 && s.focal_e4 == 10400));
    } while (!done);
    writer.join();
}
