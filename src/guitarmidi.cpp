/* GuitarMidi-LV2 Library
 * Copyright (C) 2022 Gerald Mwangi
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 3 of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General
 * Public License along with this program; if not, write to the
 * Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA  02110-1301  USA
 */

/** Include standard C headers */
#include <cassert>
#include <math.h>
#include <stdlib.h>
#include <lv2/core/lv2.h>
#include <lv2/atom/forge.h>
#include <lv2/options/options.h>
#include <lv2/buf-size/buf-size.h>
#include <lv2/urid/urid.h>
#include <lv2/log/logger.h>
#include <guitarmidi/config.hpp>
#include <guitarmidi/common.hpp>
#include <guitarmidi/filterbank.hpp>
#include <string>
#include <vector>
#include <chrono>
#include <cstring>
#include <guitarmidi/fretboard_api.hpp>
#include <midioutput.hpp>
#include <lv2logger.hpp>


typedef enum
{
	FRETBOARD_INPUT = 0,
	FRETBOARD_MIDIOUTPUT = 1,
	FRETBOARD_INPUT_GAIN = 2,
	FRETBOARD_EXPRESSIVITY = 3,
	FRETBOARD_SMOOTHING = 4,
	FRETBOARD_SMOOTHING_OFFSET = 5,
	FRETBOARD_ONSET_THRESHOLD = 6,
	FRETBOARD_OFFSET_THRESHOLD = 7,
	FRETBOARD_ONSET_ENERGY_THRESHOLD = 8,
	FRETBOARD_OFFSET_ENERGY_THRESHOLD = 9,
	FRETBOARD_AUDIO_OUTPUT = 10,
	FRETBOARD_NOTE_SELECT = 11,
	FRETBOARD_HARMONIC_SELECT = 12,
	FRETBOARD_FILTER_OUTPUT = 13,
	FRETBOARD_NOTE_AUDIO_OUTPUT_1 = 17,
	FRETBOARD_NOTE_AUDIO_OUTPUT_2 = 18,
	FRETBOARD_NOTE_AUDIO_OUTPUT_3 = 19,
	FRETBOARD_NOTE_AUDIO_OUTPUT_4 = 20,
	FRETBOARD_NOTE_AUDIO_OUTPUT_5 = 21,
	FRETBOARD_NOTE_AUDIO_OUTPUT_6 = 22
} PortIndex;

#ifdef WITH_AUDIO_OUTPUT
static constexpr uint32_t DEBUG_DATA_PORT = 14;
static constexpr uint32_t LATENCY_PORT = 15;
static constexpr uint32_t FREEWHEEL_PORT = 16;
#else
static constexpr uint32_t DEBUG_DATA_PORT = 10;
static constexpr uint32_t LATENCY_PORT = 11;
static constexpr uint32_t FREEWHEEL_PORT = 12;
#endif
static constexpr uint32_t FILTER_WAVEFORM_SAMPLES = 64;

/* Deadline of the producer waits while the host is free-wheeling (offline
 * render). A healthy pipeline needs a few ms per hop; this only bounds
 * pathological cases so a render can finish instead of hanging. */
static constexpr int FREEWHEEL_BACKPRESSURE_MS = 200;

struct GuitarMidiPlugin
{
	FretBoardAPI *fretboard;
	/* Per-instance log sink: created in instantiate(), deleted in cleanup()
	 * after the fretboard (which logs through a copy of the front end). One
	 * sink per instance means nothing is ever shared or replaced while
	 * another instance is starting up or in run(). */
	LV2Logger *lv2_logger = nullptr;
	Logger logger;
	LV2_Atom_Sequence *debug_output = nullptr;
	LV2_Atom_Forge debug_forge;
	float *latency_output = nullptr;
	float *freewheel_input = nullptr;
	bool freewheel_active = false;
	float debug_tick = 0.0f;
	uint64_t debug_samples_since_update = 0;
	uint64_t debug_update_interval_samples = 2400;
	/* Heap scratch for the debug vector: 38 KB is too much for the stack
	 * of an audio thread. */
	std::vector<float> debug_values;
	/* Offline detection for hosts that render without driving
	 * lv2:freeWheeling: run() calls that arrive consistently faster than
	 * real time mean the host is not on a clock (an export), and the
	 * pipeline then switches to the bounded hand-off on its own. */
	double sample_rate = 48000.0;
	std::chrono::steady_clock::time_point last_run;
	bool have_last_run = false;
	int fast_calls = 0;
	int realtime_calls = 0;
	bool auto_offline = false;
};

#define GUITARMIDI_URI "http://github.com/geraldmwangi/GuitarMidi-LV2"

// define URIDS options to get the buffer size and sample rate from the host
typedef struct
{
	LV2_URID_Map *map;
	LV2_URID samplerate;
	LV2_URID buffersize;
} GuitarMidiURIDs;

static void map_options(LV2_URID_Map *map, GuitarMidiURIDs *urids)
{
	urids->map = map;
	urids->samplerate = map->map(map->handle, LV2_CORE__sampleRate);
	urids->buffersize = map->map(map->handle, LV2_BUF_SIZE__maxBlockLength);
}

static LV2_Handle
instantiate(const LV2_Descriptor *descriptor,
			double rate,
			const char *bundle_path,
			const LV2_Feature *const *features)
{

	LV2_URID_Map *map = NULL;
	LV2_Log_Log *log = NULL;
	LV2_Options_Option *options = NULL;
	printf("Loading plugin\n");
	for (int i = 0; features[i]; ++i)
	{
		if (!strcmp(features[i]->URI, LV2_URID__map))
		{
			map = (LV2_URID_Map *)features[i]->data;
		}
		else if (!strcmp(features[i]->URI, LV2_LOG__log))
		{
			log = (LV2_Log_Log *)features[i]->data;
		}
		else if (!strcmp(features[i]->URI, LV2_OPTIONS__options))
		{
			options = (LV2_Options_Option *)features[i]->data;
		}
	}
	GuitarMidiPlugin *plugin = new GuitarMidiPlugin();
	plugin->lv2_logger = new LV2Logger(map, log);
	plugin->logger.setAPI(plugin->lv2_logger);

	if (!map)
	{
		plugin->logger.error("Host does not support urid:map\n");
		delete plugin->lv2_logger;
		delete plugin;
		return NULL;
	}

	// map the options to get the sample rate and buffer size
	GuitarMidiURIDs urids;
	map_options(map, &urids);
	// The queues and the scheduling bound start sized for one analysis hop
	// and grow with the blocks the host actually runs (FretBoard::process).
	// The announced buf-size:maxBlockLength is only logged: hosts routinely
	// reserve a large maximum for offline export, and sizing the schedule
	// (or the queues, at ~148 KiB per frame) from an announcement that is
	// never exercised would inflate both for nothing. Without the options
	// feature the plugin behaves identically, so the dependency needs no
	// declaring.
	auto buffer_size = BUFFER_SIZE;
	// get the sample rate and buffer size from the host options
	if (options)
	{
		for (int o = 0; options[o].key; o++)
		{
			if (options[o].key == urids.samplerate)
			{
				rate = *((double *)options[o].value);
				plugin->logger.info("Sample rate: %f\n", rate);
			}
			else if (options[o].key == urids.buffersize)
			{
				const uint32_t announced = *((uint32_t *)options[o].value);
				plugin->logger.info("Announced maximum block length: %u (schedule grows with the blocks actually run)\n", announced);
			}
		}
	}
	GuitarMidi::MidiOutputLV2 *midi = new GuitarMidi::MidiOutputLV2(map, &plugin->logger);
	plugin->sample_rate = rate;
	plugin->debug_values.resize(NUM_NOTES * 4 + NUM_FILTERS * FILTER_WAVEFORM_SAMPLES + 1);
	lv2_atom_forge_init(&plugin->debug_forge, map);
	plugin->debug_update_interval_samples = static_cast<uint64_t>(rate / 20.0);
	if (plugin->debug_update_interval_samples == 0)
		plugin->debug_update_interval_samples = 1;
	plugin->fretboard = creatFretBoard(midi, &plugin->logger);
	if (!plugin->fretboard->initialize(std::string(bundle_path), rate, buffer_size))
	{
		plugin->logger.error("Failed to initialize FretBoardAPI\n");
		delete plugin->fretboard;
		delete plugin->lv2_logger;
		delete plugin;
		return NULL;
	}
	return (LV2_Handle)plugin;
}

static void
connect_port(LV2_Handle instance,
			 uint32_t port,
			 void *data)
{
	GuitarMidiPlugin *plugin = (GuitarMidiPlugin *)instance;
	FretBoardAPI *fretboard = plugin->fretboard;
	if (port == DEBUG_DATA_PORT)
	{
		plugin->debug_output = (LV2_Atom_Sequence *)data;
		return;
	}
	if (port == LATENCY_PORT)
	{
		plugin->latency_output = (float *)data;
		return;
	}
	if (port == FREEWHEEL_PORT)
	{
		// connectionOptional: the host may leave this at NULL.
		plugin->freewheel_input = (float *)data;
		return;
	}
#ifdef WITH_AUDIO_OUTPUT
	if (port >= FRETBOARD_NOTE_AUDIO_OUTPUT_1 &&
		port <= FRETBOARD_NOTE_AUDIO_OUTPUT_6)
	{
		fretboard->setNoteAudioOutputBuffer(
			static_cast<int>(port - FRETBOARD_NOTE_AUDIO_OUTPUT_1),
			static_cast<float *>(data));
		return;
	}
#endif

	switch ((PortIndex)port)
	{
	case FRETBOARD_INPUT:
		// notecl->input = (const float *)data;
		fretboard->setAudioInput((const float *)data);
		break;

	case FRETBOARD_MIDIOUTPUT:
	{
		// printf("Connecting MIDI OUTPUT PORT\n");
		plugin->logger.info("Connecting MIDI OUTPUT PORT\n");
		GuitarMidi::MidiOutputLV2 *midi = dynamic_cast<GuitarMidi::MidiOutputLV2 *>(fretboard->getMidiOutput());
		midi->setMidiOutput((LV2_Atom_Sequence *)data);
	}
	break;

	case FRETBOARD_INPUT_GAIN:
		fretboard->setGain((float *)data);
		break;
	case FRETBOARD_EXPRESSIVITY:
		fretboard->setExpressivity((float *)data);
		break;
	case FRETBOARD_SMOOTHING:
		fretboard->setSmoothing((float *)data);
		break;
	case FRETBOARD_SMOOTHING_OFFSET:
		fretboard->setSmoothingOffset((float *)data);
		break;
	case FRETBOARD_ONSET_THRESHOLD:
		fretboard->setOnsetThreshold((float *)data);
		break;
	case FRETBOARD_OFFSET_THRESHOLD:
		fretboard->setOffsetThreshold((float *)data);
		break;
	case FRETBOARD_ONSET_ENERGY_THRESHOLD:
		fretboard->setOnsetEnergyThreshold((float *)data);
		break;
	case FRETBOARD_OFFSET_ENERGY_THRESHOLD:
		fretboard->setOffsetEnergyThreshold((float *)data);
		break;
#ifdef WITH_AUDIO_OUTPUT
	case FRETBOARD_AUDIO_OUTPUT:
		fretboard->setAudioOutputBuffer((float *)data);
		break;
	case FRETBOARD_FILTER_OUTPUT:
		fretboard->setFilterOutputBuffer((float *)data);
		break;
	case FRETBOARD_NOTE_SELECT:
		fretboard->setNoteSelectControl((float *)data);
		break;
	case FRETBOARD_HARMONIC_SELECT:
		fretboard->setHarmonicSelectControl((float *)data);
		break;
#endif
	default:
		break;
	}
}

static void
activate(LV2_Handle instance)
{
	GuitarMidiPlugin *plugin = (GuitarMidiPlugin *)instance;
	plugin->logger.info("Activating GuitarMidi-LV2 Plugin\n");
	// deactivate() stopped the inference worker; hosts deactivate and
	// re-activate around buffer-size changes and graph edits and expect a
	// working plugin afterwards.
	if (!plugin->fretboard->reactivate())
		plugin->logger.error("Failed to restart the inference worker on activation\n");
}

static void
run(LV2_Handle instance, uint32_t n_samples)
{

#ifdef WITH_TRACING_INFO
	timespec start = timer_start();
#endif
	GuitarMidiPlugin *plugin = (GuitarMidiPlugin *)instance;
	if (plugin->latency_output)
		*plugin->latency_output = (float)plugin->fretboard->getLatencyFrames();

	// Offline detection: a host that renders without driving
	// lv2:freeWheeling used to get a silent export, because the real-time
	// drop policy refuses every frame when the audio outruns the worker.
	// run() calls that arrive sustainedly faster than real time (four in a
	// row at less than 70% of the block duration) cannot come from a host
	// on a clock - it would drift ahead of its own DAC - so the plugin takes
	// that as an offline render and switches to the bounded hand-off on its
	// own. Disengaging again takes a sustained real-time pace (sixteen
	// consecutive calls), because a block under the hand-off legitimately
	// takes about the worker's time per hop and must not flip the policy
	// back and forth. A freewheel port value of 1 engages the hand-off
	// directly; a stale 0 never outranks the observed pace.
	const auto now = std::chrono::steady_clock::now();
	if (plugin->have_last_run && n_samples > 0)
	{
		const double expected = static_cast<double>(n_samples) / plugin->sample_rate;
		const double actual = std::chrono::duration<double>(now - plugin->last_run).count();
		if (actual < expected * 0.7)
		{
			++plugin->fast_calls;
			plugin->realtime_calls = 0;
		}
		else
		{
			++plugin->realtime_calls;
			plugin->fast_calls = 0;
		}
	}
	plugin->last_run = now;
	plugin->have_last_run = true;
	if (plugin->fast_calls >= 4 && !plugin->auto_offline)
	{
		plugin->auto_offline = true;
		plugin->realtime_calls = 0;
		plugin->logger.info("run() is ahead of real time; switching to the offline hand-off\n");
	}
	else if (plugin->realtime_calls >= 16 && plugin->auto_offline)
	{
		plugin->auto_offline = false;
		plugin->logger.info("run() is back on real time; switching to the real-time drop policy\n");
	}

	// lv2:freeWheeling: hosts set this while rendering offline (export,
	// freewheeling). Switch the pipeline from the real-time drop policy to
	// the bounded hand-off so the render keeps every note at real-time
	// timing, and back when the host returns to real time. The port at 1 is
	// the explicit signal; a port that is absent (it is
	// connectionOptional) or simply never driven to 1 must not force the
	// drop policy onto an offline render, so a sustained faster-than-real-
	// time pace switches to the hand-off as well (see above).
	const bool freewheeling = plugin->auto_offline ||
	                          (plugin->freewheel_input != nullptr &&
	                           *plugin->freewheel_input >= 0.5f);
	if (freewheeling != plugin->freewheel_active)
	{
		plugin->freewheel_active = freewheeling;
		plugin->fretboard->setBackpressureMs(
			freewheeling ? FREEWHEEL_BACKPRESSURE_MS : 0);
	}
	plugin->fretboard->process(n_samples);
	if (plugin->debug_output)
	{
		plugin->debug_samples_since_update += n_samples;
		const bool send_debug_data = plugin->debug_samples_since_update >=
			plugin->debug_update_interval_samples;
		if (send_debug_data)
			plugin->debug_samples_since_update %= plugin->debug_update_interval_samples;

		lv2_atom_forge_set_buffer(&plugin->debug_forge,
			(uint8_t *)plugin->debug_output, plugin->debug_output->atom.size);
		LV2_Atom_Forge_Frame sequence_frame;
		if (lv2_atom_forge_sequence_head(&plugin->debug_forge, &sequence_frame, 0))
		{
			if (send_debug_data)
			{
				float *const values = plugin->debug_values.data();
				float smoothed_energies[NUM_NOTES];
				float momentary_confidences[NUM_NOTES];
				float momentary_energies[NUM_NOTES];
				float filter_waveforms[NUM_FILTERS * FILTER_WAVEFORM_SAMPLES];
				plugin->fretboard->getNoteDebugData(values, smoothed_energies,
					momentary_confidences, momentary_energies);
				plugin->fretboard->getFilterWaveforms(filter_waveforms, FILTER_WAVEFORM_SAMPLES);
				for (uint32_t i = 0; i < NUM_NOTES; ++i)
				{
					values[NUM_NOTES + i] = smoothed_energies[i];
					values[NUM_NOTES * 2 + i] = momentary_confidences[i];
					values[NUM_NOTES * 3 + i] = momentary_energies[i];
				}
				for (uint32_t i = 0; i < NUM_FILTERS * FILTER_WAVEFORM_SAMPLES; ++i)
					values[NUM_NOTES * 4 + i] = filter_waveforms[i];
				plugin->debug_tick = 1.0f - plugin->debug_tick;
				values[NUM_NOTES * 4 + NUM_FILTERS * FILTER_WAVEFORM_SAMPLES] = plugin->debug_tick;

				lv2_atom_forge_frame_time(&plugin->debug_forge, 0);
				lv2_atom_forge_vector(&plugin->debug_forge, sizeof(float),
					plugin->debug_forge.Float,
					NUM_NOTES * 4 + NUM_FILTERS * FILTER_WAVEFORM_SAMPLES + 1, values);
			}
			lv2_atom_forge_pop(&plugin->debug_forge, &sequence_frame);
		}
	}
#ifdef WITH_TRACING_INFO
	auto delay = timer_end(start);
	plugin->logger.info("processing in %ld ns\n", delay);
#endif
}

static void
deactivate(LV2_Handle instance)
{
	GuitarMidiPlugin *plugin = (GuitarMidiPlugin *)instance;
	plugin->logger.info("Deactivating GuitarMidi-LV2 Plugin\n");
	plugin->fretboard->finalize();
}

static void
cleanup(LV2_Handle instance)
{
	GuitarMidiPlugin *plugin = (GuitarMidiPlugin *)instance;
	plugin->logger.info("Cleaning up GuitarMidi-LV2 Plugin\n");
	// The fretboard (and its worker) logs through the sink: delete it first.
	delete plugin->fretboard;
	delete plugin->lv2_logger;
	delete plugin;
}

static const void *
extension_data(const char *uri)
{
	(void)uri;
	// No instance handle here, so there is no per-instance sink to log
	// through; saying nothing is better than logging to another instance's.
	return NULL;
}

static const LV2_Descriptor descriptor = {
	GUITARMIDI_URI,
	instantiate,
	connect_port,
	activate,
	run,
	deactivate,
	cleanup,
	extension_data};

LV2_SYMBOL_EXPORT
const LV2_Descriptor *
lv2_descriptor(uint32_t index)
{
	switch (index)
	{
	case 0:
		return &descriptor;
	default:
		return NULL;
	}
}
