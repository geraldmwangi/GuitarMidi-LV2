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
#include <midioutput.hpp>
#include <guitarmidi/logging.hpp>
using namespace GuitarMidi;
MidiOutputLV2::MidiOutputLV2(LV2_URID_Map *map, const Logger *logger)
    : m_logger(logger != nullptr ? *logger : Logger())
{
    if(map)
    {
        lv2_atom_forge_init(&m_forge, map);
        m_midiEvent = map->map(map->handle, LV2_MIDI__MidiEvent);
       
    }
    m_midioutput=0;
}

bool MidiOutputLV2::forge_midimessage(const uint8_t *const buffer,
                                   uint32_t size, int64_t frames)
{
    LV2_Atom midiatom;
    midiatom.type = m_midiEvent;
    midiatom.size = size;

    if (0 == lv2_atom_forge_frame_time(&m_forge, frames))
    {
        // I/O on the audio path is not real-time safe; the logger is
        // rate-limited by only reporting the first failure of a sequence.
        if (!m_reportedForgeFailure)
        {
            m_logger.error("lv2_atom_forge_frame_time failed (MIDI output buffer full?)\n");
            m_reportedForgeFailure = true;
        }
        return false;
    }
    if (0 == lv2_atom_forge_raw(&m_forge, &midiatom, sizeof(LV2_Atom)))
    {
        if (!m_reportedForgeFailure)
        {
            m_logger.error("lv2_atom_forge_raw failed (MIDI output buffer full?)\n");
            m_reportedForgeFailure = true;
        }
        return false;
    }
    if (0 == lv2_atom_forge_raw(&m_forge, buffer, size * sizeof(uint8_t)))
    {
        if (!m_reportedForgeFailure)
        {
            m_logger.error("lv2_atom_forge_raw failed (MIDI output buffer full?)\n");
            m_reportedForgeFailure = true;
        }
        return false;
    }
    lv2_atom_forge_pad(&m_forge, size * sizeof(uint8_t) + sizeof(LV2_Atom));
    // lv2_atom_forge_frame_time(&m_forge, frames);
    // lv2_atom_forge_raw(&m_forge, &midiatom, sizeof(LV2_Atom));
    // lv2_atom_forge_raw(&m_forge, buffer, size*sizeof(uint8_t));
    // lv2_atom_forge_pad(&m_forge, size*sizeof(uint8_t)+sizeof(LV2_Atom));

    return true;
}

void MidiOutputLV2::setMidiOutput(LV2_Atom_Sequence *output)
{
    m_midioutput = output;
    // if (m_midioutput)
    // {
    //     const uint32_t out_capacity = m_midioutput->atom.size;
    //     lv2_atom_forge_set_buffer(&m_forge, (uint8_t *)m_midioutput, out_capacity);
    //     lv2_atom_forge_sequence_head(&m_forge, &m_frame, 0);
    // }
}

void MidiOutputLV2::initializeSequence()
{
    if (m_midioutput && !m_sequenceOpen)
    {
        const uint32_t out_capacity = m_midioutput->atom.size;
        lv2_atom_forge_set_buffer(&m_forge, (uint8_t *)m_midioutput, out_capacity);
        lv2_atom_forge_sequence_head(&m_forge, &m_frame, 0);
        m_sequenceOpen = true;
    }
}
void MidiOutputLV2::finalizeSequence()
{
    if (m_midioutput && m_sequenceOpen)
    {
        lv2_atom_forge_pop(&m_forge, &m_frame);
        m_sequenceOpen = false;
    }
}
void MidiOutputLV2::sendMidiMessage(uint8_t midinote[3], int64_t frames)
{

    bool messagesent = false;
    for (int i = 0; i < 1 && !messagesent; i++)
        messagesent = forge_midimessage(midinote, 3, frames);
    if (!messagesent)
    {
        if (!m_reportedForgeFailure)
        {
            m_logger.error("Failed to send midinote (%d,%d,%d); MIDI events will be missing until the buffer grows\n",
                           midinote[0], midinote[1], midinote[2]);
            m_reportedForgeFailure = true;
        }
    }
}