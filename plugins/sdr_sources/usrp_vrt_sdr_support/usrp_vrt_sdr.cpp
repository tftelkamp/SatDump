#include "usrp_vrt_sdr.h"
#include "../../src-interface/recorder/recorder.h"

void USRPVRTSource::set_gains()
{
    if (!is_started)
        return;

    usrp_device->set_rx_gain(gain, channel);
    logger->debug("Set USRP gain to %f", gain);
}

void USRPVRTSource::open_sdr()
{
    uhd::device_addrs_t devlist = uhd::device::find(uhd::device_addr_t());

    uhd::device_addr_t addr = devlist[std::stoi(d_sdr_id)];

    // USB transport parameters, optimal values from testing
    addr["recv_frame_size"] = "8000"; // RX frame size

#ifdef __APPLE__
    // macOS appears to have a max size of 1024, iti s not happy above that
    addr["num_recv_frames"] = "1024"; // RX buffer size
#else
    addr["num_recv_frames"] = "1900"; // RX buffer size
#endif

    // addr["send_frame_size"] = "8000";      // TX frame size
    // addr["num_send_frames"] = "1900";      // TX buffer size

    usrp_device = uhd::usrp::multi_usrp::make(addr);

    // uhd::meta_range_t master_clock_range = usrp_device->get_master_clock_rate_range();
    // usrp_device->set_master_clock_rate(master_clock_range.stop());

    uhd::usrp::subdev_spec_t sub_boards = usrp_device->get_rx_subdev_spec();
    channel_option_str = "";
    for (int i = 0; i < (int)sub_boards.size(); i++)
    {
        logger->trace("USRP has " + usrp_device->get_rx_subdev_name(i) + " in slot " + sub_boards[i].db_name);
        channel_option_str += usrp_device->get_rx_subdev_name(i) + " (" + sub_boards[i].db_name + ")" + '\0';
    }
}

void USRPVRTSource::open_channel()
{
    if (channel >= (int)usrp_device->get_rx_num_channels())
        throw satdump_exception("Channel " + std::to_string(channel) + " is invalid!");

    // Get gain range
    gain_range = usrp_device->get_rx_gain_range(channel);

    usrp_antennas = usrp_device->get_rx_antennas(channel);
    antenna_option_str = "";
    for (int i = 0; i < (int)usrp_antennas.size(); i++)
    {
        antenna_option_str += usrp_antennas[i] + '\0';
        logger->trace("USRP has antenna option %s", usrp_antennas[i].c_str());
    }

    if (external_ref) {
        usrp_device->set_clock_source("external");
    }

    if (use_pps) {
        usrp_device->set_time_source("external");
    }

    logger->info("Clock source is %s", usrp_device->get_clock_source(0).c_str());
    logger->info("Time source is %s", usrp_device->get_time_source(0).c_str());
}

void USRPVRTSource::set_settings(nlohmann::json settings)
{
    d_settings = settings;

    channel = getValueOrDefault(d_settings["channel"], channel);
    antenna = getValueOrDefault(d_settings["antenna"], antenna);
    gain = getValueOrDefault(d_settings["gain"], gain);
    bit_depth = getValueOrDefault(d_settings["bit_depth"], bit_depth);

    if (bit_depth == 8)
        selected_bit_depth = 0;
    else if (bit_depth == 16)
        selected_bit_depth = 1;

    if (is_started)
    {
        set_gains();
    }
}

nlohmann::json USRPVRTSource::get_settings()
{

    d_settings["channel"] = channel;
    d_settings["antenna"] = antenna;
    d_settings["gain"] = gain;
    d_settings["bit_depth"] = bit_depth;

    return d_settings;
}

void USRPVRTSource::open()
{
    open_sdr();
    is_open = true;
    open_channel();
    usrp_device.reset();
}

void USRPVRTSource::start()
{
    // VRT
    vrt_init_packet(&p);
    vrt_init_data_packet(&p);
    p.fields.stream_id = 0;
    frame_count = 0;

    ref_locked = true;
    ref_locked_state = true;
    context_changed = true;
    first_frame = true;

    // ZMQ
    context = zmq_ctx_new();
    // zmq_ctx_set (context, ZMQ_IO_THREADS, io_threads);

    uint16_t main_port = DEFAULT_MAIN_PORT + MAX_CHANNELS*instance;

    int rc;
    zmq_server = zmq_socket(context, ZMQ_PUB);
    rc = zmq_setsockopt (zmq_server, ZMQ_SNDHWM, &hwm, sizeof hwm);
    assert(rc == 0);
    std::string connect_string = "tcp://*:" + std::to_string(main_port);
    rc = zmq_bind(zmq_server, connect_string.c_str());
    assert (rc == 0);

    last_context = std::chrono::steady_clock::now() - std::chrono::milliseconds(2*VRT_CONTEXT_INTERVAL);
    // end VRT ZMQ

    DSPSampleSource::start();
    open_sdr();
    open_channel();

    uint64_t current_samplerate_value = current_samplerate.get();

    // satdump::RecorderApplication ra;
    // int decimation = ra.getXConv();

    logger->debug("Set USRP samplerate to " + std::to_string(current_samplerate_value));
    usrp_device->set_rx_rate(current_samplerate_value, channel);
    // usrp_device->set_rx_bandwidth(current_samplerate, channel);

    if (antenna >= (int)usrp_device->get_rx_antennas(channel).size())
        throw satdump_exception("Antenna " + std::to_string(antenna) + " is invalid!");

    usrp_device->set_rx_antenna(usrp_antennas[antenna], channel);

    is_started = true;

    set_frequency(d_frequency);

    set_gains();

    struct timeval time_now{};
    gettimeofday(&time_now, nullptr);

    // Non-PPS
    usrp_device->set_time_now(uhd::time_spec_t(time_now.tv_sec, (double)time_now.tv_usec / 1e6));

    if (use_pps) {
        uint32_t usrp_seconds;
        double pps_offset = 0;
        do {
            gettimeofday(&time_now, nullptr);
            time_t integer_time = (time_t)((double)time_now.tv_sec + (double)time_now.tv_usec/1e6 + 2.0 - pps_offset);
            uhd::time_spec_t set_pps_time = uhd::time_spec_t(integer_time + pps_offset);
            logger->info("Wait for PPS sync...");
            usrp_device->set_time_unknown_pps(set_pps_time);
            // boost::this_thread::sleep_for(boost::chrono::milliseconds(2100));
            std::this_thread::sleep_for(std::chrono::milliseconds(2100));
            gettimeofday(&time_now, nullptr);
            usrp_seconds = usrp_device->get_time_now().get_full_secs();
        } while (usrp_seconds != time_now.tv_sec);

        timestamp_calibration_time = (uint32_t)usrp_seconds;
        logger->info("Done...");
    }

    logger->info("UHD Device time last PPS  %.6f seconds", usrp_device->get_time_last_pps().get_real_secs());
    logger->info("UHD Device time right now %.6f seconds", usrp_device->get_time_now().get_real_secs());
    gettimeofday(&time_now, nullptr);
    logger->info("Host Clock time:          %.6f seconds", time_now.tv_sec + (double)time_now.tv_usec / 1e6);

    uhd::stream_args_t sargs;
    sargs.channels.clear();
    sargs.channels.push_back(channel);
    sargs.cpu_format = "fc32";
    sargs.otw_format = "sc16";

    usrp_streamer = usrp_device->get_rx_stream(sargs);

    thread_should_run = true;
    work_thread = std::thread(&USRPVRTSource::mainThread, this);

    uhd::stream_cmd_t stream_cmd(uhd::stream_cmd_t::STREAM_MODE_START_CONTINUOUS);

    if (int_second) {
        stream_cmd.time_spec  = usrp_device->get_time_now().get_full_secs() + 1;
        stream_cmd.stream_now = false;
    }
    else {
        stream_cmd.time_spec  = uhd::time_spec_t();
        stream_cmd.stream_now = true;
    }
    usrp_streamer->issue_stream_cmd(stream_cmd);
}

void USRPVRTSource::vrtzmq(uhd::rx_metadata_t md, int cnt) {
    const auto now = std::chrono::steady_clock::now();
    const auto time_since_last_context = now - last_context;

    if (first_frame) {
        logger->info("First frame: %u samples, %u full secs, %.09f frac secs",
           cnt, md.time_spec.get_full_secs(), md.time_spec.get_frac_secs() );
        first_frame = false;
    }

    // Context
    if (time_since_last_context > std::chrono::milliseconds(VRT_CONTEXT_INTERVAL)) {
        last_context = now;
        // logger->info("Context update");

        uint32_t buffer[VRT_DATA_PACKET_SIZE];

        // VITA 49
        struct vrt_packet pc;
        vrt_init_packet(&pc);
        vrt_init_context_packet(&pc);

        pc.fields.integer_seconds_timestamp = md.time_spec.get_full_secs();
        pc.fields.fractional_seconds_timestamp = (uint64_t)1e12 * md.time_spec.get_frac_secs();

        pc.fields.stream_id = 1<<0;

        if (external_ref) {
            ref_locked = usrp_device->get_mboard_sensor("ref_locked").to_bool();
            if (ref_locked_state != ref_locked) {
                context_changed = true;
                ref_locked_state = ref_locked;
                logger->info("External reference lock state changed: %s\n", (ref_locked ? "locked" : "unlocked"));
            }
        }

        int64_t if_freq = DSPSampleSource::get_xconv_freq();

        pc.if_context.bandwidth                         = usrp_device->get_rx_bandwidth(channel); // 0.8*usrp->get_rx_rate(); // bandwith is set to 80% of sample rate
        pc.if_context.sample_rate                       = usrp_device->get_rx_rate(channel);
        pc.if_context.rf_reference_frequency            = usrp_device->get_rx_freq(channel) + if_freq;
        pc.if_context.rf_reference_frequency_offset     = 0;
        pc.if_context.if_reference_frequency            = if_freq; // 0 for Zero-IF
        pc.if_context.if_band_offset                    = 0; //lo_offset;  //todo
        pc.if_context.gain.stage1                       = usrp_device->get_rx_gain(channel);
        pc.if_context.gain.stage2                       = 0;

        pc.if_context.state_and_event_indicators.has.reference_lock = true;
        pc.if_context.state_and_event_indicators.reference_lock = external_ref && ref_locked;

        pc.if_context.state_and_event_indicators.has.calibrated_time = true;
        pc.if_context.state_and_event_indicators.calibrated_time = use_pps;

        if (timestamp_calibration_time != 0) {
            pc.if_context.has.timestamp_calibration_time = true;
            pc.if_context.timestamp_calibration_time = timestamp_calibration_time;
        }

        int32_t rv = vrt_write_packet(&pc, buffer, VRT_DATA_PACKET_SIZE, true);
        if (rv < 0) {
            fprintf(stderr, "Failed to write packet: %s\n", vrt_string_error(rv));
        }
        zmq_send (zmq_server, buffer, rv*4, 0);
    }

    // DATA
    p.fields.integer_seconds_timestamp = md.time_spec.get_full_secs();
    p.fields.fractional_seconds_timestamp = (uint64_t)1e12 * md.time_spec.get_frac_secs();
    p.header.packet_count = (uint8_t)frame_count%16;

    // std::shared_ptr<dsp::stream<complex_t>> output_stream;

    int16_t iq_buffer[VRT_SAMPLES_PER_PACKET*2];

    for (int i = 0; i < cnt; i++) {
        iq_buffer[i*2]   = 32768.0*((float*)output_stream->writeBuf)[i*2];
        iq_buffer[i*2+1] = 32768.0*((float*)output_stream->writeBuf)[i*2+1];
    }

    p.body = (char*)iq_buffer;
    p.fields.stream_id = 1<<0;

    zmq_msg_t msg;
    int rc = zmq_msg_init_size (&msg, VRT_DATA_PACKET_SIZE*4);
    int32_t rv = vrt_write_packet(&p, zmq_msg_data(&msg), VRT_DATA_PACKET_SIZE, true);    
    zmq_msg_send(&msg, zmq_server, 0);
    zmq_msg_close(&msg);

    frame_count++;
}

void USRPVRTSource::mainThread()
{
    uhd::rx_metadata_t meta;

    // int buffer_size = std::min<int>(samplerate_widget.get_value() / 250, dsp::STREAM_BUFFER_SIZE);

    int buffer_size = VRT_SAMPLES_PER_PACKET;

    while (thread_should_run)
    {
        int cnt = usrp_streamer->recv(output_stream->writeBuf, buffer_size, meta, 1.0);
        vrtzmq(meta, cnt);
        if (cnt > 0)
            output_stream->swap(cnt);
        if (meta.error_code != meta.ERROR_CODE_NONE)
            logger->error("USRP Stream error %s", meta.strerror().c_str());
    }
}

void USRPVRTSource::stop()
{
    thread_should_run = false;
    logger->info("Waiting for the thread...");
    if (is_started)
        output_stream->stopWriter();
    if (work_thread.joinable())
        work_thread.join();
    logger->info("Thread stopped");
    if (is_started)
    {
        usrp_streamer->issue_stream_cmd(uhd::stream_cmd_t::STREAM_MODE_STOP_CONTINUOUS);
        usrp_streamer.reset();
        usrp_device.reset();
    }
    is_started = false;
    zmq_close(zmq_server);
    zmq_ctx_destroy(context);
}

void USRPVRTSource::close() { is_open = false; }

void USRPVRTSource::set_frequency(uint64_t frequency)
{
    if (is_started)
    {
        usrp_device->set_rx_freq(frequency, channel);
        logger->debug("Set USRP frequency to %d", frequency);
    }
    DSPSampleSource::set_frequency(frequency);
}

void USRPVRTSource::drawControlUI()
{
    if (is_started)
        RImGui::beginDisabled();

    if (RImGui::Combo("Channel", &channel, channel_option_str.c_str()) && is_open)
    {
        open_sdr();
        open_channel();
        usrp_streamer.reset();
        usrp_device.reset();
    }

    RImGui::Combo("Antenna", &antenna, antenna_option_str.c_str());

    // samplerate_widget.render();
    current_samplerate.draw();

    // if (RImGui::Combo("Bit depth", &selected_bit_depth,
    //                   "8-bits\0"
    //                   "16-bits\0"))
    // {
    //     if (selected_bit_depth == 0)
    //         bit_depth = 8;
    //     else if (selected_bit_depth == 1)
    //         bit_depth = 16;
    // }

    // ImGui::InputInt("Port##usrp_vrt_port", &port);
    ImGui::InputInt("Instance##usrp_vrt_instance", &instance);
    ImGui::Checkbox("External Reference##usrp_vrt_ext_ref", &external_ref);
    ImGui::Checkbox("PPS sync##usrp_vrt_pps", &use_pps);
    ImGui::Checkbox("Integer second##usrp_int_sec", &int_second);

    if (is_started)
        RImGui::endDisabled();

    // Gain settings
    if (is_open)
    {
        if (RImGui::SteppedSliderFloat("Gain", &gain, gain_range.start(), gain_range.stop()))
            set_gains();
    }
    else // Defaults for using UI when device is not attached (config export)
        RImGui::SteppedSliderFloat("Gain", &gain, 0, 60);
}

void USRPVRTSource::set_samplerate(uint64_t samplerate)
{
    current_samplerate.set(samplerate);    
    // if (!samplerate_widget.set_value(samplerate, 0))
    //     throw satdump_exception("Unsupported samplerate : " + std::to_string(samplerate) + "!");
}

uint64_t USRPVRTSource::get_samplerate() {
    // return samplerate_widget.get_value();
    return current_samplerate.get();
}

std::vector<dsp::SourceDescriptor> USRPVRTSource::getAvailableSources()
{
    std::vector<dsp::SourceDescriptor> results;

    uhd::device_addrs_t devlist = uhd::device::find(uhd::device_addr_t());

    uint64_t i = 0;
    for (const uhd::device_addr_t &dev : devlist)
    {
        std::string type = dev.has_key("product") ? dev["product"] : dev["type"];
        results.push_back({"usrp_vrt", "USRP+VRT " + type + " " + dev["serial"], std::to_string(i)});
        i++;
    }

    return results;
}
