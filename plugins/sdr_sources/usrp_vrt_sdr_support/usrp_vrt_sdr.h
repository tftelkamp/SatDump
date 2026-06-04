#pragma once

#include "common/dsp_source_sink/dsp_sample_source.h"
#include <uhd.h>
#include <uhd/device.hpp>
#include <uhd/usrp/multi_usrp.hpp>
#include "logger.h"
#include "common/rimgui.h"
#include <thread>
#include <chrono>
#include "common/widgets/double_list.h"

#include <zmq.h>
#include "vrt-tools.h"

class USRPVRTSource : public dsp::DSPSampleSource
{
protected:
    bool is_open = false, is_started = false;

    uhd::usrp::multi_usrp::sptr usrp_device;
    uhd::rx_streamer::sptr usrp_streamer;
    uhd::gain_range_t gain_range;

    satdump::widgets::NotatedNum<uint64_t> current_samplerate = satdump::widgets::NotatedNum<uint64_t>("Samplerate##usrp_vrt_rate", 0, "sps");
    satdump::widgets::NotatedNum<int64_t> current_lo_offset = satdump::widgets::NotatedNum<int64_t>("LO offset##usrp_vrt_lo", 0, "Hz");

    std::string channel_option_str;
    std::vector<std::string> usrp_antennas;
    std::string antenna_option_str;

    int channel = 0;
    int antenna = 0;
    float gain = 0;
    int lo_offset = 0;

    // VRT
    int port = 50100;
    int instance = 0;
    bool use_port = false;
    int hwm = 10000;

    bool use_pps = false;
    bool external_ref = false;
    bool int_second = true;

    bool first_frame = true;

    bool ref_locked = true;
    bool ref_locked_state = true;
    bool context_changed = true;

    struct vrt_packet p;
    uint32_t frame_count;

    uint32_t timestamp_calibration_time = 0;

    std::chrono::time_point<std::chrono::steady_clock> last_context;

    void *zmq_server;
    void *context;

    // end VRT

    void set_gains();

    void open_sdr();
    void open_channel();
    void vrtzmq(uhd::rx_metadata_t md, int cnt);

    std::thread work_thread;
    bool thread_should_run = false;
    void mainThread();
  

public:
    USRPVRTSource(dsp::SourceDescriptor source) : DSPSampleSource(source)
    {
    }

    ~USRPVRTSource()
    {
        stop();
        close();
    }

    void set_settings(nlohmann::json settings);
    nlohmann::json get_settings();

    void open();
    void start();
    void stop();
    void close();

    void set_frequency(uint64_t frequency);

    void drawControlUI();

    void set_samplerate(uint64_t samplerate);
    uint64_t get_samplerate();

    static std::string getID() { return "usrp_vrt"; }
    static std::shared_ptr<dsp::DSPSampleSource> getInstance(dsp::SourceDescriptor source) { return std::make_shared<USRPVRTSource>(source); }
    static std::vector<dsp::SourceDescriptor> getAvailableSources();
};