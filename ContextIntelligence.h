#pragma once
// ContextIntelligence - deterministic, evidence-linked search context (Phase C).
//
// Builds a frame of the documents and pages the user engaged with in a window (with the evidence
// behind each one) and scores search candidates against it for consumers such as FindMyFile
// (GetSearchContext / ScoreCandidates). Fully deterministic: no model is involved.

#include "ActivityStore.h"
#include <map>
#include <string>
#include <vector>

namespace WarpJson { class Value; class Writer; }

namespace ContextIntelligence
{
    constexpr const char* RuleVersion = "task-evidence-1";
    constexpr int64_t FreshnessMs = 300000;

    struct Card
    {
        std::string id, key, type, display, title, app, workspace, artifactId, resolution;
        std::vector<std::string> support, actions, sources;
        int64_t firstMs = 0, lastMs = 0, activeMs = 0, exposureMs = 0, passiveMs = 0, idleMs = 0, unknownMs = 0;
        double quality = 0, engagement = 0;
        bool eligible = false;
    };
    struct Task
    {
        std::string id, label, workspace;
        std::vector<std::string> entities, support;
        int64_t startMs = 0, endMs = 0;
        bool primary = false;
    };
    struct Frame
    {
        int64_t startMs = 0, endMs = 0, asOfMs = 0, watermark = 0, latestMs = 0;
        bool available = false, historical = false, partial = true, truncated = false, redacted = false;
        bool selectionTruncated = false;
        std::string presence, coverageJson;
        std::vector<Card> cards;
        std::vector<Task> tasks;
        std::vector<EvidenceRelation> relations;
        std::vector<EpisodeRecord> episodes;
        std::vector<ArtifactAlias> aliases;
    };
    // An entity observed in the window, with references to the evidence rows behind it.
    struct EntityInput
    {
        std::string entityKey, entityType, display, title, resolution;
        std::vector<std::string> evidenceRefs;
        double score = 0;
    };
    struct Candidate
    {
        std::string key, name, title;
        double baseScore = 0;
        bool exact = false;
        std::string candidateId;
    };
    struct CandidateFeatures
    {
        std::string key, identity = "unseen", fallback;
        bool found = false, eligible = false;
        double taskFit = 0, activity = 0, relation = 0, quality = 0, delta = 0;
        std::vector<std::string> reasons, support;
        std::string candidateId;
    };

    Frame Build(const std::vector<EntityInput>& entities, bool historical, const std::string& presence, bool entitiesTruncated,
                const ActivityStore::EvidenceSet& evidence);
    Frame BuildSearch(const ActivityStore::EvidenceSet& evidence, bool historical, const std::string& presence);
    std::string Json(const Frame& frame);
    std::vector<CandidateFeatures> Score(const Frame& frame, const std::string& query,
                                        const std::string& intent, const std::vector<Candidate>& candidates,
                                        int64_t nowMs);
    void Write(WarpJson::Writer& writer, const CandidateFeatures& features);
}