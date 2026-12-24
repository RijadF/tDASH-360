/*
TODO: need to differentiate between FOV bufferring and segment bufferring 
*/

///Ahmeds code above
// tiled-dash-client-media-decoder.cc (Fixed Version)
#include "tiled-dash-client-media-decoder.h"
#include "tiled-dash-client.h"
#include "tiled-dash-client-fov-tracker.h"
#include "tiled-dash-client-tile-requester.h"
#include "tiled-dash-client-media-buffer.h"
#include "ns3/log.h"
#include "ns3/simulator.h"
#include "ns3/double.h" 
#include <algorithm> 
#include <cmath> 
#include <vector>    
#include <set> 

namespace ns3 {

NS_LOG_COMPONENT_DEFINE("TiledDashClientMediaDecoder");

NS_OBJECT_ENSURE_REGISTERED(TiledDashClientMediaDecoder);

TypeId
TiledDashClientMediaDecoder::GetTypeId(void) {
    static TypeId tid = TypeId("ns3::TiledDashClientMediaDecoder")
            .SetParent<Object>()
            .SetGroupName("Applications") 
            .AddConstructor<TiledDashClientMediaDecoder>()
            .AddAttribute("InitialBufferingDuration",
                          "Minimum duration of media to buffer before starting playout.",
                          TimeValue(Seconds(2)), // Reduced for testing
                          MakeTimeAccessor(&TiledDashClientMediaDecoder::m_initialBufferingDuration),
                          MakeTimeChecker())
            .AddAttribute("RebufferingDuration",
                          "Minimum duration of media to buffer to exit a rebuffering state.",
                          TimeValue(Seconds(2)), // Reduced for testing
                          MakeTimeAccessor(&TiledDashClientMediaDecoder::m_bufferingDuration),
                          MakeTimeChecker())
            ;
    return tid;
}

TiledDashClientMediaDecoder::TiledDashClientMediaDecoder()
        : m_currentSegmentId(1),//ovo bi trebalo biti 1 kako cita iz csv, stajalo je 0
          m_playoutState(PlayoutState::BUFFERING),
          m_playoutStartTime(Seconds(0.0)),
          m_totalStallTime(Seconds(0.0)),
          m_isBuffering(true),
          m_nTiles(24), //bilo 24
          //m_nTiles(25),
          m_receiveTime(0),
          m_logSegId(1),        // ADD THIS
          m_logTileId(0),        // ADD THIS
          m_segDur(Seconds(1.0)) {
    NS_LOG_FUNCTION(this);
}

TiledDashClientMediaDecoder::~TiledDashClientMediaDecoder() {
    NS_LOG_FUNCTION(this);
}

void TiledDashClientMediaDecoder::SetInitialBufferingDuration(Time initialBufferingDuration) {
    m_initialBufferingDuration = initialBufferingDuration;
}

void TiledDashClientMediaDecoder::SetBufferingDuration(Time bufferingDuration) {
    m_bufferingDuration = bufferingDuration;
}

void TiledDashClientMediaDecoder::SetNTiles(uint32_t nTiles) {
    m_nTiles = nTiles;
}

void TiledDashClientMediaDecoder::SetFovScores(const std::vector<int>& fovScores) {
    NS_LOG_WARN("Setting FoV scores inital");
    m_fovScores = fovScores;
}

// FIX K12: segment k covers media time [(k-1)*segDur, k*segDur), so it starts at (k-1)*segDur.
// Before: start + k*segDur, i.e. segment 1 was scheduled one full segment after playout started
// (1 s of "nothing" after startup) and every request deadline was one segment too generous.
Time TiledDashClientMediaDecoder::GetSegmentPlayoutTime(uint32_t segmentId) {
    uint32_t index = (segmentId > 0) ? segmentId - 1 : 0;
    return m_playoutStartTime + (index * m_segDur) + m_totalStallTime;
}

// FIX K20 (+K12): before, the loop compared GetSegmentPlayoutTime() (ABSOLUTE simulator time) with
// horizonEndTime (MEDIA time). Absolute time is larger, so the test almost always failed and FoV
// predictions rarely reached the request queue. Everything is now in media time.
std::vector<uint32_t> TiledDashClientMediaDecoder::findHorizonSegments(Time fovHorizon) {
    NS_LOG_FUNCTION(this << fovHorizon);
    std::vector<uint32_t> overlappingSegments;
    if (m_playoutState == PlayoutState::BUFFERING) {
        return overlappingSegments;
    }
    // media time now = wall time since playout start minus all stall time
    Time currentPlayoutTime = Simulator::Now() - m_playoutStartTime - m_totalStallTime;
    if (m_playoutState == PlayoutState::REBUFFERING) {
        currentPlayoutTime -= (Simulator::Now() - m_stallStartTime); // media time is frozen during a stall
    }
    Time horizonEndTime = currentPlayoutTime + fovHorizon;
    // segment k covers [(k-1)*segDur, k*segDur): the horizon end lies in segment floor(t/segDur)+1
    uint32_t latestSegmentId = static_cast<uint32_t>(std::floor(horizonEndTime.GetSeconds() / m_segDur.GetSeconds())) + 1;
    uint32_t lastSegment = m_client->GetVideoSegments() - 1;
    latestSegmentId = std::min(latestSegmentId, lastSegment);
    NS_LOG_DEBUG("findHorizonSegments: media time " << currentPlayoutTime.GetSeconds() << "s, horizon end "
                 << horizonEndTime.GetSeconds() << "s, segments " << m_currentSegmentId << ".." << latestSegmentId);
    for (uint32_t segmentId = m_currentSegmentId; segmentId <= latestSegmentId; ++segmentId) {
        overlappingSegments.push_back(segmentId);
    }
    return overlappingSegments;
}

void TiledDashClientMediaDecoder::newTileReceived(uint32_t segmentId, uint32_t tileId) {
    NS_LOG_FUNCTION(this << segmentId << tileId);
    m_receiveTime=Simulator::Now();
    NS_LOG_INFO("newTileReceived: Segment " << segmentId << ", Tile " << tileId);

    // Remove tile from missing tiles
    if (m_missingTiles.find(segmentId) != m_missingTiles.end()) {
        m_missingTiles[segmentId].erase(tileId);
        if (m_missingTiles[segmentId].empty()) {
            m_logSegId = segmentId;
            m_logTileId = tileId; 
            m_missingTiles.erase(segmentId);
            NS_LOG_INFO("newTileReceived: All missing tiles received for segment " << segmentId);
        }
    }
    
    // Trigger immediate state update
    UpdatePlayoutState();
}

uint32_t TiledDashClientMediaDecoder::GetCurrentSegmentId() {
    return m_currentSegmentId;
}
//radio sa ovom
// FIX K25 / stall model: rewritten.
// Before: (1) a segment that was due but not complete was retried every 100 us while the state stayed
// PLAYOUT, so the waiting time was never counted as a stall; (2) a stall was started by the buffer
// right after the LAST buffered segment was consumed (i.e. while it was still playing), overcounting
// stalls by up to one segment; (3) in FOVCHANGE nothing rescheduled ConsumeTiles, so playout could
// freeze without any stall being counted.
// After: when a segment is due, it is either played (state -> PLAYOUT, next segment scheduled) or a
// stall starts at that moment (state -> REBUFFERING). The stall ends in UpdatePlayoutState().
void TiledDashClientMediaDecoder::ConsumeTiles() {
    NS_LOG_FUNCTION(this << " for segment " << m_currentSegmentId);
    NS_LOG_INFO("ConsumeTiles: Attempting to consume segment " << m_currentSegmentId);

    if (!m_client || !m_client->GetMediaBuffer()) {
         NS_LOG_ERROR("Client or media buffer not set. Cannot consume.");
         return;
    }

    uint32_t totalNumSegments = m_client->GetVideoSegments();
    if (m_currentSegmentId+1>= totalNumSegments && m_client->GetMediaBuffer()->endPlayout(m_client->GetVideoSegments()-1)) {
        NS_LOG_INFO("Video ended. Stopping playout.");
        StopPlayout();
        return;
    }

    // Missing-tile records of segments that are already behind the playhead no longer matter.
    for (auto it = m_missingTiles.begin(); it != m_missingTiles.end(); ) {
        if (it->first < m_currentSegmentId) it = m_missingTiles.erase(it); else ++it;
    }

    std::vector<TiledDashClientMediaBuffer::TileConsumptionState> consumptionStates =
            m_client->GetMediaBuffer()->ConsumeTiles(m_currentSegmentId, m_fovScores);

    bool missingTiles = false;
    uint32_t missingCount = 0;
    for (uint32_t tileId = 0; tileId < consumptionStates.size(); ++tileId) {
        if (consumptionStates[tileId] == TiledDashClientMediaBuffer::TILE_UNAVAILABLE) {
            m_missingTiles[m_currentSegmentId].insert(tileId);
            missingTiles = true;
            missingCount++;
        }
    }
    if (missingTiles) {
        NS_LOG_INFO("ConsumeTiles: Found " << missingCount << " missing tiles for segment " << m_currentSegmentId);
        RequestMissingTiles();
    }

    bool consumed = m_client->GetMediaBuffer()->GetConsumedSegment() >= m_currentSegmentId;

    if (m_playoutState == PlayoutState::PLAYOUT || m_playoutState == PlayoutState::FOVCHANGE) {
        if (consumed) {
            if (m_playoutState == PlayoutState::FOVCHANGE) {
                m_playoutState = PlayoutState::PLAYOUT;      // the new viewport is on screen
                NotifyBufferStateChange(m_playoutState);
            }
            if (m_isBuffering) {
                NS_LOG_INFO("ConsumeTiles: first segment after startup");
                m_isBuffering = false;
            } else {
                NS_LOG_INFO("ConsumeTiles: Moving to next segment " << (m_currentSegmentId + 1));
                m_currentSegmentId++;
            }
            ScheduleConsumeTiles();
        } else {
            NS_LOG_INFO("ConsumeTiles: segment " << m_currentSegmentId << " is due but not playable -> stall");
            EnterRebuffering();
        }
    } else {
        // BUFFERING / REBUFFERING: only bookkeeping, the transitions are made in UpdatePlayoutState()
        UpdatePlayoutState();
    }

    if (m_client && m_client->GetTileRequester())
    {
        m_client->GetTileRequester()->ProcessTileRequestQueue();
    }
}

// FIX K25: one place that starts a stall
void TiledDashClientMediaDecoder::EnterRebuffering() {
    if (m_playoutState == PlayoutState::REBUFFERING) {
        return;
    }
    m_stallStartTime = Simulator::Now();
    m_playoutState = PlayoutState::REBUFFERING;
    NS_LOG_INFO("EnterRebuffering: stall starts at " << m_stallStartTime.GetSeconds() << "s, segment " << m_currentSegmentId);
    NotifyBufferStateChange(m_playoutState);
    if (m_client->GetFovTracker()) {
        m_client->GetFovTracker()->HaltFovTracking();
    }
    if (m_nextSegmentEvent.IsPending()) {
        Simulator::Cancel(m_nextSegmentEvent);
    }
    UpdatePlayoutState(); // requests the missing segments and ends the stall at once if possible
}

void TiledDashClientMediaDecoder::StopPlayout() {
    NS_LOG_FUNCTION(this);
    NS_LOG_INFO("StopPlayout: Stopping at segment " << m_currentSegmentId);

    if (m_nextSegmentEvent.IsPending()) {
        Simulator::Cancel(m_nextSegmentEvent);
    }

    if (m_client && m_client->GetMediaBuffer()) {
        m_client->GetMediaBuffer()->FlushTileInfoLog();
    }
    
    if (m_client) {
        m_client->NotifyPlayoutComplete(); 
    }
}

void TiledDashClientMediaDecoder::ScheduleConsumeTiles() {
    NS_LOG_FUNCTION(this);

    Time nextSegmentTime = GetSegmentPlayoutTime(m_currentSegmentId) - Simulator::Now();
    if (nextSegmentTime <= Seconds(0)) {
        nextSegmentTime =MicroSeconds(100); // Small delay to avoid immediate scheduling, bilo je 0.001, bilo 0.1
    }
    NS_LOG_INFO("ScheduleConsumeTiles: Next segment in " << nextSegmentTime.GetSeconds() << " seconds");
    m_nextSegmentEvent = Simulator::Schedule(nextSegmentTime, &TiledDashClientMediaDecoder::ConsumeTiles, this);
}

//Nova verzija updatte ispod kod koji nije radio dobro kada udje u rebuffering-ver 3

//

// Method to notify buffer of state changes
//dodano 03.08 i 04.08 buffer i 06.08 
void TiledDashClientMediaDecoder::NotifyBufferStateChange(PlayoutState newState) {
    NS_LOG_FUNCTION(this << "Notifying buffer of state change to " << GetStateString(newState));
    
    if (m_client && m_client->GetMediaBuffer()) {
        // Convert media decoder state to buffer state enum
        TiledDashClientMediaBuffer::PlayoutState bufferState;
        
        switch (newState) {
            case BUFFERING:
                bufferState = TiledDashClientMediaBuffer::BUFFERING;
                break;
            case REBUFFERING:
                bufferState = TiledDashClientMediaBuffer::REBUFFERING;
                break;
            case PLAYOUT:
                bufferState = TiledDashClientMediaBuffer::PLAYOUT;
                break;
            case FOVCHANGE:
                bufferState = TiledDashClientMediaBuffer::FOVCHANGE;
                break;
            default:
                NS_LOG_ERROR("Unknown playout state");
                return;
        }
        
        m_client->GetMediaBuffer()->UpdatePlayoutState(bufferState);
        NS_LOG_INFO("NotifyBufferStateChange: Buffer notified of state " << GetStateString(newState));
    } else {
        NS_LOG_ERROR("NotifyBufferStateChange: Client or media buffer not available");
    }
}

//new updateplayout state 09.08
// Enhanced UpdatePlayoutState method with buffer level consideration

//0909
//************************** IMA DOLE ISTO U KODU STVARI KOJE SAM JA ZAKOM sa \zvijezda
// FIX (rewritten, see the K-numbers inline). Before/after summary:
//  BUFFERING -> PLAYOUT: StartTracking() is now called AFTER the first ConsumeTiles is scheduled. Before,
//    on a 1x1 grid StartTracking() called HandleFovChange(), which ran a nested ConsumeTiles() and left a
//    second, uncancelled ConsumeTiles chain running in parallel.
//  REBUFFERING -> PLAYOUT (K24/K25/K29): before, the only condition was BDL >= RebufferingDuration. That
//    could never be met near the end of the video (stall never ended) and ignored whether the segment
//    on screen was actually complete. Now: the current segment must be playable AND
//    BDL >= min(RebufferingDuration, content left in the video).
//  PLAYOUT/FOVCHANGE: no longer starts a stall here (ConsumeTiles does that when a segment is due);
//    FOVCHANGE -> PLAYOUT now reschedules ConsumeTiles if nothing is scheduled (K25 freeze).
void TiledDashClientMediaDecoder::UpdatePlayoutState()
{
    NS_LOG_FUNCTION(this);
    NS_LOG_INFO("UpdatePlayoutState: Current state = " << GetStateString(m_playoutState) << ", current segment = " << m_currentSegmentId);
    PlayoutState previousState = m_playoutState;

    if (m_playoutState == PlayoutState::BUFFERING) {
        uint32_t unconsumedSegments = m_client->GetMediaBuffer()->GetUnconsumedSegments();
        Time bufferedDuration = unconsumedSegments * m_segDur;
        NS_LOG_INFO("UpdatePlayoutState: Buffered duration = " << bufferedDuration.GetSeconds()
                    << "s, Required = " << m_initialBufferingDuration.GetSeconds() << "s");
        if (bufferedDuration >= m_initialBufferingDuration) {
            m_playoutState = PlayoutState::PLAYOUT;
            m_currentSegmentId = 1;
            m_playoutStartTime = Simulator::Now();
            if (m_fovScores.empty() || std::all_of(m_fovScores.begin(), m_fovScores.end(),
                                       [](int score) { return score == -1; })) {
                NS_LOG_WARN("UpdatePlayoutState: Invalid FOV scores (empty or all -1), using defaults");
                m_fovScores.assign(m_nTiles, 3);
            }
            NS_LOG_INFO("UpdatePlayoutState: Transitioned from BUFFERING to PLAYOUT");
            NotifyBufferStateChange(m_playoutState);
            ScheduleConsumeTiles();
            if (m_client->GetFovTracker()) {
                NS_LOG_INFO("UpdatePlayoutState: Starting FOV tracking...");
                m_client->GetFovTracker()->StartTracking();
            }
        }
    }
    else if (m_playoutState == PlayoutState::REBUFFERING) {
        Ptr<TiledDashClientMediaBuffer> buffer = m_client->GetMediaBuffer();
        Time currentBufferLevel = buffer->GetCurrentBufferDuration();
        uint32_t lastSegment = m_client->GetVideoSegments() - 1;
        Time contentLeft = (lastSegment >= m_currentSegmentId) ? (lastSegment - m_currentSegmentId + 1) * m_segDur : Time(0);
        Time needed = std::min(m_bufferingDuration, contentLeft);
        bool currentPlayable = buffer->IsSegmentPlayable(m_currentSegmentId, m_fovScores);
        bool bufferSufficient = currentBufferLevel >= needed;
        NS_LOG_INFO("UpdatePlayoutState: REBUFFERING check - current segment playable: " << (currentPlayable ? "Yes" : "No")
                    << ", Buffer level: " << currentBufferLevel.GetSeconds() << "s, Required: " << needed.GetSeconds() << "s");
        if (currentPlayable && bufferSufficient) {
            m_playoutState = PlayoutState::PLAYOUT;
            NotifyBufferStateChange(m_playoutState);
            Time stallDuration = Simulator::Now() - m_stallStartTime;
            m_totalStallTime = m_totalStallTime + stallDuration;
            NS_LOG_INFO("UpdatePlayoutState: stall of " << stallDuration.GetSeconds() << "s ended, total " << m_totalStallTime.GetSeconds() << "s");
            if (m_client->GetFovTracker()) {
                m_client->GetFovTracker()->ResumeTrackFov(stallDuration);
            }
            buffer->UpdateTileStallDuration(m_currentSegmentId, m_logTileId, stallDuration);
            ScheduleConsumeTiles();
        }
        else {
            NS_LOG_INFO("UpdatePlayoutState: Still in rebuffering, requesting more content");
            std::vector<int> fovScores;
            if (m_client->GetFovTracker()) {
                fovScores = m_client->GetFovTracker()->GetCurrentFovScores();
            }
            if (fovScores.empty()) {
                fovScores = m_fovScores; // tracker not started yet / 1x1 grid
            }
            std::vector<uint32_t> segIds;
            uint32_t maxSegments = m_client->GetVideoSegments();
            for (uint32_t i = 0; i < 3 && (m_currentSegmentId + i) < maxSegments; i++) {
                segIds.push_back(m_currentSegmentId + i);
            }
            if (!segIds.empty() && m_client->GetTileRequester()) {
                m_client->GetTileRequester()->UpdateTileRequestQueue(fovScores, segIds);
            }
        }
    }
    else if (m_playoutState == PlayoutState::FOVCHANGE) {
        bool hasMissingTiles = false;
        for (const auto& entry : m_missingTiles) {
            if (entry.first >= m_currentSegmentId && !entry.second.empty()) { hasMissingTiles = true; break; }
        }
        if (!hasMissingTiles) {
            m_playoutState = PlayoutState::PLAYOUT;
            NS_LOG_INFO("UpdatePlayoutState: Transitioning from FOVCHANGE to PLAYOUT as no missing tiles.");
            NotifyBufferStateChange(m_playoutState);
            if (!m_nextSegmentEvent.IsPending()) {
                ScheduleConsumeTiles();
            }
        }
    }

    if (previousState != m_playoutState) {
        NS_LOG_INFO("UpdatePlayoutState: State changed from " << GetStateString(previousState)
                    << " to " << GetStateString(m_playoutState));
    }
}
//******************************

//not used
void TiledDashClientMediaDecoder::CheckAndHandleRebuffering() {
    NS_LOG_FUNCTION(this);
    
    // Only proceed if we are currently playing
    if (m_playoutState == PLAYOUT || m_playoutState == PlayoutState::FOVCHANGE) {
        // Add null pointer checks
        if (!m_client || !m_client->GetMediaBuffer()) {
            NS_LOG_ERROR("CheckAndHandleRebuffering: Client or MediaBuffer is null");
            return;
        }
        
        Time currentBufferLevel = m_client->GetMediaBuffer()->GetCurrentBufferDuration();
        bool hasMissingTiles = !m_missingTiles.empty();
        bool bufferDepleted = currentBufferLevel <= Time(0);
        
        // *** NEW: Trigger rebuffering for either condition ***
        if (hasMissingTiles || (bufferDepleted && m_client->GetMediaBuffer()->GetUnconsumedSegments()==0)) { //bilo || bufferDepleted
            if (hasMissingTiles && bufferDepleted) {
                NS_LOG_INFO("CheckAndHandleRebuffering: Rebuffering triggered due to both missing tiles AND buffer depletion (BDL: " << currentBufferLevel.GetSeconds() << "s) for segment " << m_currentSegmentId);
            } else if (hasMissingTiles) {
                NS_LOG_INFO("CheckAndHandleRebuffering: Rebuffering triggered due to missing tiles for segment " << m_currentSegmentId);
            } else {
                NS_LOG_INFO("CheckAndHandleRebuffering: Rebuffering triggered due to buffer depletion (BDL: " << currentBufferLevel.GetSeconds() << "s) for segment " << m_currentSegmentId);
            }
            
            // Update the decoder's state
            m_playoutState = REBUFFERING;
            
            // Immediately notify the buffer of the state change
            m_client->GetMediaBuffer()->UpdatePlayoutState(TiledDashClientMediaBuffer::REBUFFERING);
            
            // Set the stall start time for later calculation
            m_stallStartTime = Simulator::Now();
            
            // Halt FOV tracking and cancel pending events
            if (m_client->GetFovTracker()) {
                m_client->GetFovTracker()->HaltFovTracking();
            }
            if (m_nextSegmentEvent.IsPending()) {
                Simulator::Cancel(m_nextSegmentEvent);
            }

        } else {
            NS_LOG_INFO("CheckAndHandleRebuffering: No rebuffering needed. Buffer level: " << currentBufferLevel.GetSeconds() << "s, Missing tiles: " << (hasMissingTiles ? "Yes" : "No"));
        }
    }
}
//not used- used by buffer to let media decoder know that the buffer is depleated
void TiledDashClientMediaDecoder::HandleBufferDepletion() {
    NS_LOG_FUNCTION(this);
    NS_LOG_WARN("HandleBufferDepletion: Buffer has been depleted, forcing transition to REBUFFERING");
    
    // Only handle if we're currently in PLAYOUT,  ---stajalo|| m_playoutState == PlayoutState::FOVCHANGE
    //DODAVANJEEE
    if (m_playoutState == PlayoutState::PLAYOUT) {
        m_stallStartTime = Simulator::Now();
        m_playoutState = PlayoutState::REBUFFERING;
        
        NS_LOG_INFO("HandleBufferDepletion: Transitioned from PLAYOUT to REBUFFERING due to buffer depletion at " << m_stallStartTime.GetSeconds() << "s");
        
        // Notify buffer of the state change
        NotifyBufferStateChange(m_playoutState);
        
        // Halt FOV tracking and cancel pending events
        if (m_client->GetFovTracker()) {
            m_client->GetFovTracker()->HaltFovTracking();
        }
        if (m_nextSegmentEvent.IsPending()) {
            Simulator::Cancel(m_nextSegmentEvent);
        }

        // Request additional segments to refill buffer
        if (m_client->GetTileRequester()) {
            uint32_t additionalSegmentsNeeded = static_cast<uint32_t>(std::ceil(m_bufferingDuration.GetSeconds() / m_segDur.GetSeconds()));
            uint32_t nextIncompleteSegment = m_client->GetMediaBuffer()->GetNextSegmentId();
            
            std::vector<int> fovScores;
            if (m_client->GetFovTracker()) {
                fovScores = m_client->GetFovTracker()->GetCurrentFovScores();
            } else {
                fovScores = m_fovScores;
            }
            std::vector<uint32_t> segIds;
            
            uint32_t maxSegments = m_client->GetVideoSegments();
            uint32_t segmentsToRequest = std::min(additionalSegmentsNeeded, static_cast<uint32_t>(3));
            
            for (uint32_t i = 0; i < segmentsToRequest && (nextIncompleteSegment + i) < maxSegments; i++) {
                uint32_t segmentId = nextIncompleteSegment + i;
                segIds.push_back(segmentId);
                NS_LOG_INFO("HandleBufferDepletion: Queuing segment " << segmentId << " for buffer replenishment");
            }
            
            if (!segIds.empty()) {
                m_client->GetTileRequester()->UpdateTileRequestQueue(fovScores, segIds);
                NS_LOG_INFO("HandleBufferDepletion: Requesting tiles for " << segIds.size() 
                           << " segments to replenish depleted buffer.");
            }
        }
    } else {
        NS_LOG_WARN("HandleBufferDepletion: Called but current state is " << GetStateString(m_playoutState) << ", not PLAYOUT");
    }
}

std::string TiledDashClientMediaDecoder::GetStateString(PlayoutState state) {
    switch (state) {
        case BUFFERING: return "BUFFERING";
        case REBUFFERING: return "REBUFFERING";
        case PLAYOUT: return "PLAYOUT";
        case FOVCHANGE: return "FOVCHANGE";
        default: return "UNKNOWN";
    }
}

void TiledDashClientMediaDecoder::RequestMissingTiles() {
    NS_LOG_FUNCTION(this);
    std::vector<int> fovScores(m_nTiles, -1);
    std::vector<uint32_t> segIds;
    for (const auto& segmentPair : m_missingTiles) {
        segIds.push_back(segmentPair.first);
        for (uint32_t tileId : segmentPair.second) {
            // FIX: m_fovScores can be shorter than m_nTiles (K19), so guard the read
            if (tileId < fovScores.size() && tileId < m_fovScores.size()) {
                fovScores[tileId] = m_fovScores[tileId];
            }
        }
    }
    if (!segIds.empty() && m_client->GetTileRequester()) {
        m_client->GetTileRequester()->UpdateTileRequestQueue(fovScores, segIds);
        NS_LOG_INFO("RequestMissingTiles: Requested tiles for " << segIds.size() << " segments");
    }
}
//od 0909
// FIX: before, a FoV change (1) overwrote BUFFERING/REBUFFERING with FOVCHANGE and (2) ran ConsumeTiles()
// immediately when nothing was scheduled, which could play the next segment before it was due and
// start a second ConsumeTiles chain. Now it only records the new viewport outside playout, and during
// playout it schedules ConsumeTiles at the segment's due time instead of calling it.
void TiledDashClientMediaDecoder::HandleFovChange(const std::vector<int>& newFovScores) {
    NS_LOG_FUNCTION(this);
    m_fovScores = newFovScores;
    if (m_playoutState == PlayoutState::BUFFERING || m_playoutState == PlayoutState::REBUFFERING) {
        NS_LOG_INFO("HandleFovChange: viewport updated while " << GetStateString(m_playoutState));
        return;
    }
    if (m_playoutState != PlayoutState::FOVCHANGE) {
        m_playoutState = PlayoutState::FOVCHANGE;
        NotifyBufferStateChange(m_playoutState);
    }
    if (!m_nextSegmentEvent.IsPending()) {
        ScheduleConsumeTiles();
    }
}
// Add the missing method declaration
void TiledDashClientMediaDecoder::ForceStateUpdate() {
    NS_LOG_FUNCTION(this);
    NS_LOG_INFO("ForceStateUpdate: Forcing state update check");
    UpdatePlayoutState();
}

//playout je bio i prije ali je prosiren sa linijama 937-941
void TiledDashClientMediaDecoder::StartPlayout() {
    NS_LOG_FUNCTION(this);

    if (m_isBuffering) {
       //dodano notify buffer state 03 i 04.08 buffer,05 i 06
       NotifyBufferStateChange(m_playoutState);
       //izbacio ovo 28.08-scheduel
       ScheduleConsumeTiles(); // Start scheduling ConsumeTiles()

        //dodano ispod za FoV change sistem kada je upaljen

    }
   // Playout will start after the initial buffering duration
}

} // namespace ns3
