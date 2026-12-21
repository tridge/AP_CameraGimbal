#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "camera_app/config.h"
#include "apcam/APC_Config.h"
#include "camera_app/survey.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <initializer_list>
#include <math.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void write_config(int fd, const char *text)
{
    size_t length = strlen(text);
    assert(write(fd, text, length) == (ssize_t)length);
    assert(close(fd) == 0);
}

int main(int argc, char **argv)
{
    char path[] = "/tmp/camera-app-config-XXXXXX";
    char error[160] = "";
    struct ca_config config;
    int fd;

    if (argc > 1) {
        ca_config_defaults(&config);
        assert(ca_config_load(&config, argv[1], error, sizeof(error)) == 0);
        assert(!config.log_disarmed);
    }
    ca_config_defaults(&config);
    assert(!config.log_disarmed);
    assert(!config.network_capture);
    assert(strcmp(config.timezone, "GMT") == 0);
    const auto *timezone_field = APC_Config::find("general", "timezone");
    assert(timezone_field);
    for (const auto &zone : APC_Timezone::zones) {
        assert(APC_Config::validate(*timezone_field, zone.name));
    }
    assert(APC_Config::validate(*timezone_field, "GMT-10"));
    assert(!APC_Config::validate(*timezone_field, "Australia/Sydny"));
    assert(config.photo_scope == CA_PHOTO_SCOPE_ALL);
    assert(config.orientation == CA_MOUNT_AUTO);
    assert(config.uart_protocol == CA_UART_NONE);
    assert(config.main_resolution == CA_VIDEO_1080P);
    assert(config.sub_resolution == CA_VIDEO_720P);
    assert(config.recording_resolution == CA_VIDEO_2160P);
    assert(config.main_codec == CA_VIDEO_H265);
    assert(config.recording_codec == CA_VIDEO_H265);
    assert(config.sub_codec == CA_VIDEO_H264);
    assert(config.brightness == 50);
    assert(config.position_targeting);
    assert(config.gimbal_vehicle_state);
    assert(config.support.video1_port == 0U);
    assert(config.support.video2_port == 0U);
    assert(config.support.video3_port == 0U);
    assert(!strcmp(config.support.video3_name, "Raw Thermal (16-bit)"));
    {
        ca_config trial = config;
        trial.support.enabled = true;
        strcpy(trial.support.host, "localhost");
        trial.support.video1_port = 40001;
        trial.support.video3_port = 40003;
        assert(APC_Config::support_valid(&trial.support));
        trial.support.video3_port = 40001;
        assert(!APC_Config::support_valid(&trial.support));
        trial.support.video3_port = 40003;
        trial.support.video3_name[0] = 0;
        assert(!APC_Config::support_valid(&trial.support));
        int index = ca_config_param_find("PROXY_VID3_PORT");
        assert(index >= 0);
    }
    assert(config.autorecord == CA_AUTORECORD_DISABLED);
    assert(config.lidar == CA_LIDAR_WHEN_ARMED);
    assert(config.raw_stream_fps == 5 && config.raw_record_fps == 5);
    assert(config.mavlink_system_id == 0U);
    assert(config.mavlink_camera_component_id == 100U);
    assert(config.mavlink_tcp_port == 16001U);
    assert(config.mavlink_udp_port == 16001U);
    assert(config.tracking_method == CA_TRACK_RATE);
    assert(CA_TRACK_ANGLE == 0 && CA_TRACK_RATE == 1);
    assert(config.video_telemetry_format == CA_VIDEO_TELEMETRY_MISB);

    fd = mkstemp(path);
    assert(fd >= 0);
    write_config(fd,
                 "# replacement config\n"
                 "[general]\n"
                 "timezone = Australia/Brisbane\n"
                 "unknown_future_option = 1\n"
                 "[capture]\n"
                 "photo_scope = all\n"
                 "[mount]\norientation = inverted\n"
                 "[uart]\nprotocol = mavlink\n"
                 "[mavlink]\nposition_targeting = false\ngimbal_state = false\ntracking_method = angle\n"
                 "system_id = 42\ntcp_port = 14600\nudp_port = 14601\n"
                 "[thermal]\npalette = ironbow\ngain = low\n"
                 "[recording]\nautorecord = true\nresolution = 3840x2160\n"
                 "[stream.main]\nresolution = 3840x2160\ncodec = h265\n"
                 "[stream.sub]\nresolution = 1920x1080\ncodec = h264\n"
                 "[image]\nbrightness = 61\nsaturation = 62\n"
                 "contrast = 63\nexposure_compensation = -5\n"
                 "iso = 800\nshutter = 1/250\nmetering = spot\n"
                 "white_balance = cloudy\n");
    assert(ca_config_load(&config, path, error, sizeof(error)) == 0);
    assert(config.video_telemetry_format == CA_VIDEO_TELEMETRY_MISB); // Missing key uses the new default.
    const size_t telemetry = (size_t)ca_config_param_find("VIDEO_META_FMT");
    assert(ca_config_param_save(&config, path, telemetry, CA_VIDEO_TELEMETRY_MISB) == 0);
    ca_config_defaults(&config);
    assert(ca_config_load(&config, path, error, sizeof(error)) == 0);
    assert(config.video_telemetry_format == CA_VIDEO_TELEMETRY_MISB);
    assert(ca_config_param_save(&config, path, telemetry, 2) < 0);
    assert(ca_config_param_save(&config, path, telemetry, -1) < 0);
    assert(ca_config_param_save(&config, path, telemetry, .5f) < 0);
    assert(ca_config_param_save(&config, path, telemetry, NAN) < 0);
    assert(ca_config_param_save(&config, path, telemetry, CA_VIDEO_TELEMETRY_APCG) == 0);
    ca_config saved_apcg;
    ca_config_defaults(&saved_apcg);
    assert(ca_config_load(&saved_apcg, path, error, sizeof(error)) == 0);
    assert(saved_apcg.video_telemetry_format == CA_VIDEO_TELEMETRY_APCG); // Explicit saved choice survives.
    assert(CA_VIDEO_TELEMETRY_APCG == 0 && CA_VIDEO_TELEMETRY_MISB == 1);
    assert(strcmp(config.timezone, "Australia/Brisbane") == 0);
    assert(config.photo_scope == CA_PHOTO_SCOPE_ALL);
    assert(strcmp(ca_photo_scope_name(config.photo_scope), "all") == 0);
    assert(config.orientation == CA_MOUNT_INVERTED);
    assert(config.uart_protocol == CA_UART_MAVLINK);
    assert(!config.position_targeting);
    assert(!config.gimbal_vehicle_state);
    assert(config.tracking_method == CA_TRACK_ANGLE);
    ca_config retained;
    ca_config_defaults(&retained);
    assert(ca_config_load(&retained, path, error, sizeof(error)) == 0);
    assert(retained.tracking_method == CA_TRACK_ANGLE);
    assert(retained.mavlink_tcp_port == 14600 && retained.mavlink_udp_port == 14601);
    assert(config.mavlink_system_id == 42U);
    assert(config.mavlink_tcp_port == 14600U);
    assert(config.mavlink_udp_port == 14601U);
    assert(config.thermal_palette == CA_PALETTE_IRONBOW);
    assert(!APCAM_HAVE_THERMAL_GAIN || config.thermal_gain == CA_THERMAL_GAIN_LOW);
    assert(config.autorecord == CA_AUTORECORD_ENABLED);
    assert(config.main_resolution == CA_VIDEO_2160P);
    assert(config.sub_resolution == CA_VIDEO_1080P);
    assert(config.recording_resolution == CA_VIDEO_2160P);
    assert(config.main_codec == CA_VIDEO_H265);
    assert(config.sub_codec == CA_VIDEO_H264);
    assert(config.brightness == 61 && config.saturation == 62 &&
           config.contrast == 63 && config.exposure_compensation == -5);
    assert(config.iso == CA_ISO_800);
    assert(config.shutter == CA_SHUTTER_1_250);
    assert(config.metering == CA_METERING_SPOT);
    assert(config.white_balance == CA_WB_CLOUDY);
    assert(strcmp(ca_mount_orientation_name(config.orientation), "inverted") == 0);
    assert(strcmp(ca_video_resolution_name(config.main_resolution),
                  "3840x2160") == 0);
    assert(strcmp(ca_video_codec_name(config.main_codec), "h265") == 0);
    assert(strcmp(ca_thermal_palette_name(config.thermal_palette),
                  "ironbow") == 0);
    assert(strcmp(config.main_alias, "main.265") == 0 && config.sub_alias[0] == '\0');

    assert(ca_config_param_count() == 87U);
    assert(!config.gimbal_mount.roll && !config.gimbal_mount.pitch && !config.gimbal_mount.yaw);
    const int pitch = ca_config_param_find("CAL_G_PITCH");
    // Older firmware reads only integers, so zero must not gain decimals.
    assert(ca_config_param_save(&config, path, pitch, -.001) == 0);
    {
        char line[256];
        bool saved_zero = false;
        FILE *saved = fopen(path, "r");
        assert(saved);
        while (fgets(line, sizeof(line), saved)) saved_zero |= !strcmp(line, "mount_pitch = 0\n");
        fclose(saved);
        assert(saved_zero);
    }
    assert(ca_config_param_save(&config, path, pitch, -5.25) == 0);
    assert(ca_config_param_save(&config, path, pitch, -500) < 0);
    assert(ca_config_param_get(&config, pitch) == -5.25);
    const auto *roll = APC_Config::find("calibration", "wide_roll");
    assert(roll && APC_Config::validate(*roll, "-30") && APC_Config::validate(*roll, "30.0"));
    for (const char *invalid : {"30.001", "-30.001", "nan", "inf", "1.5x"})
        assert(!APC_Config::validate(*roll, invalid));
    for (auto &lens : config.calibration) assert(lens.focal == 10000 && !lens.roll && !lens.id);
    int cal_id = ca_config_param_find("CAL_W_ID");
    assert(ca_config_param_save(&config,path,cal_id,2147483647)==0 && config.calibration[CA_CAL_WIDE].id==2147483647);
    assert(ca_config_param_save(&config,path,cal_id,2147483648.)<0);
    assert(ca_config_param_save(&config,path,ca_config_param_find("CAL_T_FOCAL"),8999)<0);
    assert(ca_config_param_save(&config,path,ca_config_param_find("CAL_W_TILT"),-30)==0);
    assert(!config.calibration[CA_CAL_WIDE].id);
    ca_config persisted;
    ca_config_defaults(&persisted);
    assert(ca_config_load(&persisted,path,error,sizeof(error))==0 && !persisted.calibration[CA_CAL_WIDE].id);
    assert(persisted.gimbal_mount.pitch == -525);
    assert(persisted.calibration[CA_CAL_WIDE].tilt == -3000);
    const int recording_codec = ca_config_param_find("REC_CODEC");
    assert(ca_config_param_save(&config, path, recording_codec, CA_VIDEO_H264) == 0);
    assert(config.recording_codec == CA_VIDEO_H264 && config.main_codec == CA_VIDEO_H265);
    const ca_config_option *survey_options;
    int survey_min, survey_max;
    assert(config.survey.pattern==CA_SURVEY_BOTH);
    int pattern=ca_config_param_find("SURV_PATTERN");
    assert(ca_config_param_options(pattern,&survey_options,&survey_min,&survey_max)==8);
    assert(ca_config_param_save(&config,path,pattern,1)==0);
    assert(config.survey.pattern==CA_SURVEY_LEFT_RIGHT);
    assert(ca_config_param_save(&config,path,pattern,2)==0);
    assert(config.survey.pattern==CA_SURVEY_FORE_AFT);
    assert(ca_config_param_save(&config,path,pattern,3)==0);
    assert(config.survey.pattern==CA_SURVEY_FORE_ONLY);
    ca_config reloaded;
    ca_config_defaults(&reloaded);
    assert(ca_config_load(&reloaded,path,error,sizeof(error))==0);
    assert(reloaded.survey.pattern==CA_SURVEY_FORE_ONLY);
    assert(ca_config_param_save(&config,path,pattern,6)==0);
    assert(config.survey.pattern==CA_SURVEY_STARBOARD);
    assert(ca_config_param_save(&config,path,pattern,7)==0);
    assert(config.survey.pattern==CA_SURVEY_AFT_ONLY);
    assert(ca_config_param_save(&config,path,pattern,8)<0);
    assert(ca_config_param_save(&config,path,pattern,0)==0);
    int survey_lens=ca_config_param_find("SURV_LENS");
    assert(ca_config_param_options(survey_lens,&survey_options,&survey_min,&survey_max)==2);
    assert(ca_config_param_save(&config,path,survey_lens,1)==0);
    assert(ca_config_param_save(&config,path,survey_lens,2)<0);
    assert(ca_config_param_assign(&config,survey_lens,2)<0);
    assert(config.survey.lens==1 && ca_survey_photo_lens(config.survey)==1);
    assert(ca_config_param_save(&config,path,survey_lens,0)==0);
    int survey_photo=ca_config_param_find("SURV_PHOTO");
    assert(config.survey.photo==0 && ca_survey_photo_lens(config.survey)==0);
    assert(ca_config_param_options(survey_photo,&survey_options,&survey_min,&survey_max)==2);
    assert(ca_config_param_save(&config,path,survey_photo,1)==0);
    assert(config.survey.photo==1 && ca_survey_photo_lens(config.survey)==1);
    ca_config_defaults(&reloaded);
    assert(ca_config_load(&reloaded,path,error,sizeof(error))==0);
    assert(reloaded.survey.photo==1);
    assert(ca_config_param_save(&config,path,survey_photo,2)<0);
    assert(ca_config_param_assign(&config,survey_photo,2)<0);
    assert(config.survey.photo==1);
    assert(ca_config_param_save(&config,path,survey_photo,0)==0);
    int survey_side=ca_config_param_find("SURV_SIDE");
    assert(config.survey.side_pct==0);
    assert(ca_config_param_save(&config,path,survey_side,150)==0);
    ca_config_defaults(&reloaded);
    assert(ca_config_load(&reloaded,path,error,sizeof(error))==0);
    assert(reloaded.survey.side_pct==150);
    assert(ca_config_param_save(&config,path,survey_side,301)<0);
    assert(ca_config_param_save(&config,path,survey_side,0)==0);
    int survey_aim=ca_config_param_find("SURV_AIM");
    assert(config.survey.aim==CA_SURVEY_AIM_ROWS);
    assert(ca_config_param_options(survey_aim,&survey_options,&survey_min,&survey_max)==2);
    assert(ca_config_param_save(&config,path,survey_aim,1)==0);
    assert(config.survey.aim==CA_SURVEY_AIM_AHEAD);
    ca_config_defaults(&reloaded);
    assert(ca_config_load(&reloaded,path,error,sizeof(error))==0);
    assert(reloaded.survey.aim==CA_SURVEY_AIM_AHEAD);
    assert(ca_config_param_save(&config,path,survey_aim,2)<0);
    assert(ca_config_param_save(&config,path,survey_aim,0)==0);
    // An INI from before the detector has no [detect] section and loads the defaults.
    ca_config_defaults(&reloaded);
    assert(ca_config_load(&reloaded,path,error,sizeof(error))==0);
    assert(!reloaded.detect.enable && reloaded.detect.gap==32 && reloaded.detect.allow==CA_DETECT_CAPPED);
    assert(reloaded.detect.rate_hz==5 && reloaded.detect.confirm_ms==0 && reloaded.detect.lost_ms==3000);
    assert(reloaded.detect.radius_m==20 && !reloaded.detect.log);
    const struct { const char *name; int low, high, set; } detect_ranges[] = {
        {"DET_GAP",4,200,48}, {"DET_RATE_HZ",1,25,15}, {"DET_CONFIRM_MS",0,10000,500},
        {"DET_LOST_MS",1000,60000,5000}, {"DET_RADIUS_M",1,500,35},
    };
    for (const auto &r : detect_ranges) {
        int index=ca_config_param_find(r.name);
        assert(index>=0);
        assert(ca_config_param_options(index,&survey_options,&survey_min,&survey_max)==0);
        assert(survey_min==r.low && survey_max==r.high);
        if (r.low>0) assert(ca_config_param_save(&config,path,index,float(r.low-1))<0);
        assert(ca_config_param_save(&config,path,index,float(r.high+1))<0);
        assert(ca_config_param_save(&config,path,index,float(r.low))==0);
        assert(ca_config_param_save(&config,path,index,float(r.high))==0);
        assert(ca_config_param_save(&config,path,index,float(r.set))==0);
    }
    int detect_allow=ca_config_param_find("DET_ALLOW");
    assert(ca_config_param_options(detect_allow,&survey_options,&survey_min,&survey_max)==5);
    assert(ca_config_param_save(&config,path,detect_allow,5)<0);
    assert(ca_config_param_save(&config,path,detect_allow,CA_DETECT_PROPORTIONAL)==0);
    int detect_enable=ca_config_param_find("DET_ENABLE"), detect_log=ca_config_param_find("DET_LOG");
    assert(ca_config_param_is_bool(detect_enable) && ca_config_param_is_bool(detect_log));
    assert(ca_config_param_save(&config,path,detect_enable,2)<0);
    assert(ca_config_param_save(&config,path,detect_enable,1)==0);
    assert(ca_config_param_save(&config,path,detect_log,1)==0);
    ca_config_defaults(&reloaded);
    assert(ca_config_load(&reloaded,path,error,sizeof(error))==0);
    assert(reloaded.detect.enable && reloaded.detect.gap==48 && reloaded.detect.allow==CA_DETECT_PROPORTIONAL);
    assert(reloaded.detect.rate_hz==15 && reloaded.detect.confirm_ms==500 && reloaded.detect.lost_ms==5000);
    assert(reloaded.detect.radius_m==35 && reloaded.detect.log);
    assert(ca_config_param_save(&config,path,detect_enable,0)==0);
    assert(ca_config_param_save(&config,path,detect_log,0)==0);
    for (size_t i = 0; i < ca_config_param_count(); i++) {
        const char *name = ca_config_param_name(i);
        assert(strlen(name) > 0U && strlen(name) <= 16U);
        assert(ca_config_param_find(name) == (int)i);
        for (const char *c = name; *c != '\0'; c++) {
            assert(isupper((unsigned char)*c) || *c == '_' || isdigit((unsigned char)*c));
        }
        /* Every numeric kind must round-trip through its INI representation. */
        double value = ca_config_param_get(&config, i);
        assert(ca_config_param_save(&config, path, i, value) == 0);
        assert(ca_config_param_get(&config, i) == value);
    }
    assert(ca_config_param_find("TIMEZONE") == -1);
    assert(!config.osd_cross && !config.osd_thermal_fov && !config.osd_recording);
    assert(ca_config_param_save(&config,path,(size_t)ca_config_param_find("OSD_RECORD"),1)==0);
    assert(config.osd_recording);
    assert(ca_config_param_save(&config,path,(size_t)ca_config_param_find("OSD_CROSS"),1)==0);
    assert(config.osd_cross);
    assert(ca_config_param_save(&config,path,(size_t)ca_config_param_find("OSD_THERMAL_FOV"),1)==0);
    assert(config.osd_thermal_fov);
    size_t component = (size_t)ca_config_param_find("MAV_CAM_COMP_ID");
    for (unsigned value = 100; value <= 105; value++) {
        assert(ca_config_param_save(&config, path, component, (float)value) == 0);
        assert(config.mavlink_camera_component_id == value);
    }
    assert(ca_config_param_save(&config, path, component, 99) < 0);
    assert(ca_config_param_save(&config, path, component, 106) < 0);
    assert(ca_config_param_save(&config, path, component, 100.5f) < 0);
    assert(config.mavlink_camera_component_id == 105U);
    int id = ca_config_param_find("MAV_SYSID");
    assert(ca_config_param_save(&config, path, (size_t)id, 255) == 0);
    assert(config.mavlink_system_id == 255U);
    assert(ca_config_param_save(&config, path, (size_t)id, 256) < 0);
    assert(ca_config_param_save(&config, path, (size_t)id, -1) < 0);
    assert(ca_config_param_save(&config, path, (size_t)id, 1.5f) < 0);
    assert(ca_config_param_save(&config, path, (size_t)id, NAN) < 0);
    assert(ca_config_param_save(&config, path, (size_t)id, INFINITY) < 0);
    assert(config.mavlink_system_id == 255U);
    assert(ca_config_param_save(&config, path, (size_t)id, 0) == 0);
    assert(config.mavlink_system_id == 0U);
    assert(ca_config_param_save(&config, path,
        (size_t)ca_config_param_find("THERMAL_PALETTE"), 1) < 0);
    size_t stream_fps = (size_t)ca_config_param_find("RAW_STREAM_FPS");
    size_t record_fps = (size_t)ca_config_param_find("RAW_RECORD_FPS");
    assert(ca_config_param_save(&config, path, stream_fps, 10) == 0);
    assert(ca_config_param_save(&config, path, record_fps, 0) == 0);
    ca_config_defaults(&config);
    assert(ca_config_load(&config, path, error, sizeof(error)) == 0);
    assert(config.raw_stream_fps == 10 && config.raw_record_fps == 0);
    assert(ca_config_param_save(&config, path, stream_fps, 0) < 0);
    assert(ca_config_param_save(&config, path, stream_fps, 26) < 0);
    assert(ca_config_param_save(&config, path, record_fps, -1) < 0);
    assert(ca_config_param_save(&config, path, record_fps, 26) < 0);
    assert(ca_config_param_save(&config, path, record_fps, 1.5f) < 0);
    assert(ca_config_param_save(&config, path, record_fps, NAN) < 0);
    size_t autorecord = (size_t)ca_config_param_find("REC_AUTOSTART");
    assert(ca_config_param_save(&config, path, autorecord, 2) == 0);
    assert(config.autorecord == CA_AUTORECORD_WHILE_ARMED);
    ca_config_defaults(&config);
    assert(ca_config_load(&config, path, error, sizeof(error)) == 0);
    assert(config.autorecord == CA_AUTORECORD_WHILE_ARMED);
    assert(ca_config_param_get(&config, autorecord) == 2);
    assert(ca_config_param_save(&config, path, autorecord, 3) < 0);
    assert(ca_config_param_save(&config, path, autorecord, -1) < 0);
    assert(ca_config_param_save(&config, path, autorecord, 1.5f) < 0);
    FILE *saved = fopen(path, "r");
    assert(saved != NULL);
    char contents[4096] = {};
    assert(fread(contents, 1U, sizeof(contents) - 1U, saved) > 0U);
    fclose(saved);
    assert(strstr(contents, "# replacement config\n") != NULL);
    assert(strstr(contents, "autorecord = while_armed\n") != NULL);
    assert(strstr(contents, "unknown_future_option = 1\n") != NULL);
    assert(strstr(contents, "timezone = Australia/Brisbane\n") != NULL);

    fd = open(path, O_WRONLY | O_TRUNC);
    assert(fd >= 0);
    write_config(fd, "[survey]\nlens=zoom\noverlap=37\n");
    ca_config_defaults(&reloaded);
    assert(ca_config_load(&reloaded,path,error,sizeof(error))==0);
    assert(reloaded.survey.lens==1 && reloaded.survey.photo==0 && reloaded.survey.overlap==37);

    fd = open(path, O_WRONLY | O_TRUNC);
    assert(fd >= 0);
    write_config(fd, "[survey]\nphoto=2\n");
    assert(ca_config_load(&reloaded,path,error,sizeof(error))<0);

    /* Existing installations can omit new keys or repeat a section with
     * different keys. Neither case should lose settings or create duplicates. */
    fd = open(path, O_WRONLY | O_TRUNC);
    assert(fd >= 0);
    write_config(fd, "[mavlink]\ntcp_port = 12345\n"
                     "[general]\ntimezone = UTC\n"
                     "[mavlink]\nsystem_id = 42");
    assert(ca_config_param_save(&config, path, (size_t)id, 77) == 0);
    assert(ca_config_load(&config, path, error, sizeof(error)) == 0);
    assert(config.mavlink_system_id == 77U && config.mavlink_tcp_port == 12345U);
    assert(ca_config_param_save(&config, path,
        (size_t)ca_config_param_find("MAV_UDP_PORT"), 54321) == 0);
    assert(ca_config_param_save(&config, path,
        (size_t)ca_config_param_find("CAM_EV"), -6) == 0);
    assert(ca_config_load(&config, path, error, sizeof(error)) == 0);
    assert(config.mavlink_udp_port == 54321U && config.exposure_compensation == -6);
    assert(config.mavlink_system_id == 77U && config.mavlink_tcp_port == 12345U);
    assert(strcmp(config.timezone, "UTC") == 0);
    struct ca_config before_failure = config;
    assert(ca_config_param_save(&config, "/dev/null/missing.ini", (size_t)id, 3) < 0);
    assert(memcmp(&config, &before_failure, sizeof(config)) == 0);
    assert(unlink(path) == 0);
    assert(ca_config_param_save(&config, path, (size_t)id, 23) == 0);
    assert(ca_config_load(&config, path, error, sizeof(error)) == 0);
    assert(config.mavlink_system_id == 23U);

    fd = open(path, O_WRONLY | O_TRUNC);
    assert(fd >= 0);
    write_config(fd, "[capture]\nphoto_scope = visible\n");
    ca_config_defaults(&config);
    errno = 0;
    assert(ca_config_load(&config, path, error, sizeof(error)) < 0);
    assert(errno == EINVAL);
    assert(strstr(error, "photo_scope") != NULL);
    assert(unlink(path) == 0);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(fd >= 0);
    write_config(fd, "[support_proxy]\nenabled = true\nhost = localhost\n"
                     "signing = true\nsigning_passphrase = \" a phrase & ? \"\n"
                     "video1_name = Front Camera\nnetwork_address = 192.0.2.25/24\n"
                     "network_gateway = 192.0.2.1\n");
    assert(ca_config_load(&config, path, error, sizeof(error)) == 0);
    assert(config.support.enabled && config.support.signing);
    assert(config.support.video1_port == 0U && config.support.video2_port == 0U);
    assert(strcmp(config.support.signing_passphrase, " a phrase & ? ") == 0);
    assert(strcmp(config.support.video1_name, "Front Camera") == 0);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(fd >= 0);
    write_config(fd, "[stream.main]\nalias = \"\"\n[stream.sub]\nalias = sub-1.264\n");
    assert(ca_config_load(&config, path, error, sizeof(error)) == 0);
    assert(config.main_alias[0] == '\0' && strcmp(config.sub_alias, "sub-1.264") == 0);
    const char *invalid_alias[] = {"[stream.main]\nalias = a/b\n", "[stream.main]\nalias = \"a b\"\n",
                                   "[stream.sub]\nalias = ../video1\n"};
    for (size_t i = 0; i < sizeof(invalid_alias) / sizeof(invalid_alias[0]); i++) {
        fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        assert(fd >= 0);
        write_config(fd, invalid_alias[i]);
        assert(ca_config_load(&config, path, error, sizeof(error)) < 0);
        assert(strstr(error, "alias") != NULL);
    }
    const char *invalid_support[] = {
        "enabled = true\n", "host = bad/host\n", "network_address = 192.0.2.25\n",
        "network_address = 192.0.2.25/33\n", "network_gateway = bad\n",
        "enabled = true\nhost = localhost\nsigning = true\n",
        "enabled = true\nhost = localhost\nvideo1_port = 40001\nvideo2_port = 40001\n",
        "network_interface = eth0;command\n", "mavlink_port = 65536\n",
    };
    for (size_t i = 0; i < sizeof(invalid_support) / sizeof(invalid_support[0]); i++) {
        fd = open(path, O_WRONLY | O_TRUNC);
        assert(fd >= 0);
        assert(write(fd, "[support_proxy]\n", 16) == 16);
        write_config(fd, invalid_support[i]);
        ca_config_defaults(&config);
        assert(ca_config_load(&config, path, error, sizeof(error)) < 0);
    }
    const char *invalid_network[] = {
        "primary_address = 192.0.2.25\n", "primary_address = 192.0.2.25/33\n",
        "primary_address = 192.0.2.0/24\n", "primary_address = 192.0.2.255/24\n",
        "primary_address = 127.0.0.1/8\n", "secondary_address = 224.0.0.1/24\n",
        "primary_address = 192.0.2.25/24\nsecondary_address = 192.0.2.25/25\n",
        "primary_address = 192.0.2.25/24\ngateway = 198.51.100.1\n",
        "primary_address = 192.0.2.25/24\ngateway = 192.0.2.25\n",
        "interface = eth0;command\n", "interface = \"\"\n",
    };
    for (size_t i = 0; i < sizeof(invalid_network) / sizeof(invalid_network[0]); i++) {
        fd = open(path, O_WRONLY | O_TRUNC);
        assert(fd >= 0);
        assert(write(fd, "[network]\n", 10) == 10);
        write_config(fd, invalid_network[i]);
        ca_config_defaults(&config);
        assert(ca_config_load(&config, path, error, sizeof(error)) < 0);
    }
    fd = open(path, O_WRONLY | O_TRUNC);
    write_config(fd, "[network]\nprimary_address=198.51.100.27/24\n"
                     "secondary_address=192.0.2.25/24\ngateway=192.0.2.1\n");
    ca_config_defaults(&config);
    assert(ca_config_load(&config, path, error, sizeof(error)) == 0);
    assert(!config.support.enabled);
    assert(strcmp(config.network.primary_address, "198.51.100.27/24") == 0);
    assert(strcmp(config.network.secondary_address, "192.0.2.25/24") == 0);
    assert(strcmp(config.network.gateway, "192.0.2.1") == 0);
    fd = open(path, O_WRONLY | O_TRUNC);
    write_config(fd, "[network]\ncapture=true\n");
    assert(ca_config_load(&config, path, error, sizeof(error)) == 0);
    assert(config.network_capture);
    /* Legacy proxy networking migrates only when enabled, and an explicitly
     * empty new setting overrides a legacy value. */
    for (unsigned enabled = 0; enabled < 2; enabled++) {
        for (unsigned override = 0; override < 2; override++) {
            fd = open(path, O_WRONLY | O_TRUNC);
            assert(dprintf(fd, "[support_proxy]\nenabled=%s\nhost=localhost\n"
                           "network_interface=eth1\nnetwork_address=192.0.2.25/24\nnetwork_gateway=192.0.2.1\n",
                           enabled ? "true" : "false") > 0);
            write_config(fd, override ? "[network]\ninterface=eth0\nsecondary_address=\"\"\ngateway=\"\"\n" : "");
            ca_config_defaults(&config);
            assert(ca_config_load(&config, path, error, sizeof(error)) == 0);
            assert(strcmp(config.network.interface, enabled && !override ? "eth1" : "eth0") == 0);
            assert(strcmp(config.network.secondary_address, enabled && !override ? "192.0.2.25/24" : "") == 0);
            assert(strcmp(config.network.gateway, enabled && !override ? "192.0.2.1" : "") == 0);
        }
    }
    assert(unlink(path) == 0);
    puts("camera configuration tests passed");
    return 0;
}
