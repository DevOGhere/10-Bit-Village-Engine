#include "engine/world.h"
#include "cognition/llama_bridge.h" // LlamaBridge, Cognition
#include "cognition/degradation.h"  // hearsay_hop, degrade, content_word_delta
#include "cognition/coinage.h"      // coined_terms — coinage harvest
#include "infra/db.h"               // Database::persist_memory + Step 4 logging
#include <sstream>
#include <cstdlib> // std::abs
#include <cstdio>  // snprintf
#include <iterator>
#include <fstream> // §C1 wanderer_tales() lazy-load

namespace tbv {

// Word count, used as CognitionLog's token_count (a rough proxy, not a real LLM tokenizer count
// — fine for instrumentation, this isn't fed back into anything determinism-critical).
static int word_count(const std::string& s) {
    std::istringstream iss(s);
    std::string w; int n = 0;
    while (iss >> w) n++;
    return n;
}

static std::string hex64(uint64_t h) {
    char buf[20]; snprintf(buf, sizeof(buf), "%016llx", (unsigned long long)h);
    return buf;
}

// ============================================================================
// tick() — three stages: DISPATCH (one cognition event) -> APPLY (fold back) ->
// PHYSICS (unchanged from Phase 0). Cognition only runs when a bridge is attached;
// the headless Phase 0 path is therefore byte-identical to before.
// ============================================================================
void WorldState::tick() {
    // ---- §C1: world event roll/expire. Gated `if (bridge)` -- headless Phase 0 must never
    // reach this, proven by --phase0_gate (byte-identical to the pre-C1 baseline at 6000+
    // ticks, past an EVENT_CHECK_EVERY boundary). Runs BEFORE dispatch so a fresh famine is
    // visible to this tick's build_perception() call, not one tick late. ----
    if (bridge) check_world_event();
    if (bridge && v3_flags().fixMortality) process_deaths(); // V4 Phase 2; before dispatch so the heir is who acts

    // ---- A. DISPATCH: exactly ONE villager does ONE cognition event (LOCK 1). ----
    if (bridge) {
        VillagerID v = (VillagerID)(current_tick % MAX_VILLAGERS);
        dispatch_cognition(v);
    }

    // ---- B. APPLY: fold back tasks due this tick, in strict total order. ----
    std::vector<DeferredTask> tasks_to_apply;
    auto ready_it = std::stable_partition(async_queue.begin(), async_queue.end(),
        [this](const DeferredTask& t) { return t.fold_tick > current_tick; });
    tasks_to_apply.assign(std::make_move_iterator(ready_it),
                          std::make_move_iterator(async_queue.end()));
    async_queue.erase(ready_it, async_queue.end());
    std::sort(tasks_to_apply.begin(), tasks_to_apply.end());
    for (const auto& task : tasks_to_apply) apply_task(task);

    // ---- C. PHYSICS: hunger decay (UNCHANGED — keeps Phase 0 hashes byte-identical). ----
    for (uint32_t i = 0; i < MAX_VILLAGERS; ++i) {
        int32_t decay = pcg32_random_bounded_r(&pcg32_physics_state[i], 50);
        // §C1 famine: double decay while active. Scales the ALREADY-DRAWN result, never
        // changes the draw itself (pcg32_random_bounded_r's bound parameter must stay fixed
        // at 50 -- rejection sampling means a different bound consumes a different, variable
        // number of underlying pcg32 calls, which WOULD desync this stream). Redundant
        // `bridge &&` here even though active_event can only ever be set inside the
        // bridge-gated check_world_event() above -- cheap, explicit, matches this file's
        // existing defense-in-depth style.
        if (bridge && active_event == VillageEvent::FAMINE) decay *= 2;
        needs[i].hunger -= decay;
        if (needs[i].hunger < 0) needs[i].hunger = 0;
    }

    // ---- Run 3 Fix B: social & safety decay. `if (bridge)`-gated the same way §C1 events
    // are -- social decay depends on neighbours(), which is fully live headless, so leaving it
    // ungated would silently change --phase0_gate's hash (the hunger loop above is deliberately
    // UNCHANGED to keep Phase 0 byte-identical; this preserves that invariant for the new
    // fields the same way C1 did for events). Safety decay is already inert headless (FAMINE
    // only ever set inside bridge-gated check_world_event()) but gated explicitly anyway, same
    // defense-in-depth style as the redundant `bridge &&` on the famine-hunger-double above. ----
    if (bridge) {
        for (uint32_t i = 0; i < MAX_VILLAGERS; ++i) {
            if (neighbours(i).empty() && needs[i].social > SOCIAL_ISOLATION_FLOOR) {
                needs[i].social -= SOCIAL_DECAY_PER_TICK;
                if (needs[i].social < SOCIAL_ISOLATION_FLOOR) needs[i].social = SOCIAL_ISOLATION_FLOOR;
            }
            if (active_event == VillageEvent::FAMINE) {
                needs[i].safety -= SAFETY_DECAY_PER_TICK;
                if (needs[i].safety < 0) needs[i].safety = 0;
            } else if (needs[i].safety < FIXED_POINT_ONE) {
                needs[i].safety += SAFETY_RECOVERY_PER_TICK;
                if (needs[i].safety > FIXED_POINT_ONE) needs[i].safety = FIXED_POINT_ONE;
            }
        }
    }

    current_tick++;
}


// ============================================================================
// process_deaths -- V4 Phase 2 (TBV_FIX_MORTALITY). Runs at the top of tick() under `if (bridge)`.
// For each villager whose scheduled death tick is now:
//   1. LAST WORDS: the dying villager's most-salient memory, gisted, becomes an EXPERIENCE memory
//      (importance 2000) for every villager within Chebyshev r<=2, and those witnesses take a
//      safety shock (-45000). Witnesses can then retell it through the normal hearsay path.
//   2. Pending async tasks for the dead villager are purged (they would fold into the heir).
//   3. HEIR respawns in place (same cell): empty store, fresh needs, no food, 1-bit genome flip.
// All randomness is hash-seeded (no stream draws). Every wiped memory is logged as a belief death.
// ============================================================================
// A witness who later dies would otherwise quote the whole "Before dying, ..." wrapper again, nesting
// one level per generation. Peel the wrappers so only the inherited saying is passed on.
static std::string unwrap_last_words(std::string s) {
    bool peeled = false;
    while (s.rfind("Before dying, V", 0) == 0) {
        size_t p = s.find("said: \"");
        if (p == std::string::npos) break;
        s.erase(0, p + 7);
        peeled = true;
    }
    if (peeled) {
        while (!s.empty() && s.front() == '"') s.erase(0, 1);
        while (!s.empty() && s.back() == '"') s.pop_back();
    }
    return s;
}

void WorldState::process_deaths() {
    const uint32_t L = v3_flags().lifespan;
    for (uint32_t v = 0; v < MAX_VILLAGERS; ++v) {
        if (!is_death_tick(v, current_tick, L)) continue;

        std::string words;
        if (const MemoryEntry* m = stores[v].most_salient(current_tick))
            words = "Before dying, V" + std::to_string(v) + " said: \"" + v4_gist(unwrap_last_words(m->text)) + "\"";
        else
            words = "V" + std::to_string(v) + " died without a word.";

        // 1. witnesses (r<=2, excluding the dying villager)
        for (uint32_t n = 0; n < MAX_VILLAGERS; ++n) {
            if (n == v) continue;
            int dx = std::abs((int)pos_x[n] - (int)pos_x[v]), dy = std::abs((int)pos_y[n] - (int)pos_y[v]);
            if (std::max(dx, dy) > 2) continue;
            needs[n].safety -= 45000; if (needs[n].safety < 0) needs[n].safety = 0;
            MemoryEntry e;
            e.mem_id = next_mem_id++; e.tick = current_tick; e.actor_id = v; e.importance = 2000;
            e.type = MemType::EXPERIENCE; e.source_depth = 0; e.origin_mem_id = e.mem_id; e.text = words;
            std::optional<MemoryEntry> evicted = stores[n].add(e, current_tick);
            if (db) {
                db->persist_memory(run_id, n, e);
                db->log_belief_birth(run_id, e.mem_id, e.type, e.tick, e.importance, e.source_depth, fnv64_text(e.text));
                if (evicted) db->mark_belief_death(run_id, evicted->mem_id, current_tick, evicted->origin_mem_id);
            }
        }

        // 2. purge pending tasks of the dead villager
        async_queue.erase(std::remove_if(async_queue.begin(), async_queue.end(),
            [v](const DeferredTask& t) { return t.villager_id == v; }), async_queue.end());

        // 3. heir: log + wipe + respawn
        uint16_t g_before = genomes[v].pack();
        if (db) for (const auto& m : stores[v].all())
            db->mark_belief_death(run_id, m.mem_id, current_tick, m.origin_mem_id);
        uint64_t h = splitmix64_avalanche(((uint64_t)v << 20) ^ (current_tick * 0x9E3779B97F4A7C15ULL) ^ 0xDEAD);
        uint8_t* traits[5] = { &genomes[v].aggression, &genomes[v].generosity, &genomes[v].curiosity,
                               &genomes[v].sociability, &genomes[v].suspicion };
        *traits[h % 5] ^= (uint8_t)(1u << ((h >> 8) & 1));
        if (v3_flags().fixRecord) {
            graves.push_back(Grave{pos_x[v], pos_y[v], current_tick, words});
            if (graves.size() > MAX_GRAVES) graves.erase(graves.begin());
        }
        stores[v] = CognitiveStore();
        needs[v] = Needs();
        holding_food[v] = 0;
        last_dream_tick[v] = current_tick;
        if (db) db->log_life_event(run_id, current_tick, v, generation(v, current_tick, L), g_before,
                                   genomes[v].pack(), words, pos_x[v], pos_y[v]);
    }
}

// §C1 -- ~20 hand-written lines, deterministic pick (own event RNG stream, not text
// generation). Lazy-loaded once, CWD-relative like assets/dict_en.txt.
static const std::vector<std::string>& wanderer_tales() {
    static const std::vector<std::string> tales = [] {
        std::vector<std::string> out;
        std::ifstream f("assets/wanderer_tales.txt");
        std::string line;
        while (std::getline(f, line)) if (!line.empty()) out.push_back(line);
        return out;
    }();
    return tales;
}

constexpr int32_t WANDERER_IMPORTANCE = 1800; // "above band -> gets retold immediately" (plan §C1)

// ============================================================================
// check_world_event — §C1 roll (every EVENT_CHECK_EVERY ticks) + famine expiry. Only ever
// called from tick() inside `if (bridge)`, so headless Phase 0 never reaches this function
// at all -- not just "the roll happens to not fire," the code is structurally unreachable.
// ============================================================================
void WorldState::check_world_event() {
    if (active_event == VillageEvent::FAMINE && current_tick >= event_start_tick + EVENT_DURATION) {
        active_event = VillageEvent::NONE;
    }

    if (active_event != VillageEvent::NONE || current_tick % EVENT_CHECK_EVERY != 0) return;

    uint32_t roll = (uint32_t)pcg32_random_bounded_r(&pcg32_event_state, 100);
    if (roll < 25) {
        active_event = VillageEvent::FAMINE;
        event_start_tick = current_tick;
        return;
    }
    if (roll >= 50) return; // 50-99: nothing this window

    // WANDERER (25-49): one-shot, no ongoing state. Two more draws off the SAME dedicated
    // event stream -- target villager, then which tale -- isolated the same way physics vs
    // cognition already is, so this never touches any other stream's consumption order.
    const auto& tales = wanderer_tales();
    if (tales.empty()) return; // asset missing -- fail quiet, not crash (mirrors coinage.h's
                                // fallback-empty-set behavior when its dict file is absent)
    uint32_t target = (uint32_t)pcg32_random_bounded_r(&pcg32_event_state, (int32_t)MAX_VILLAGERS);
    uint32_t idx    = (uint32_t)pcg32_random_bounded_r(&pcg32_event_state, (int32_t)tales.size());

    MemoryEntry e;
    e.mem_id        = next_mem_id++;
    e.tick          = current_tick;
    e.actor_id      = target;
    e.importance    = WANDERER_IMPORTANCE;
    e.type          = MemType::EXPERIENCE;
    e.source_depth  = 0;
    e.origin_mem_id = e.mem_id; // self-origin, same convention as a firsthand ACTION memory
    e.text          = tales[idx];
    std::optional<MemoryEntry> evicted = stores[target].add(e, current_tick);
    if (db) {
        db->persist_memory(run_id, target, e);
        db->log_belief_birth(run_id, e.mem_id, e.type, e.tick, e.importance, e.source_depth,
                             fnv64_text(e.text));
        if (evicted) db->mark_belief_death(run_id, evicted->mem_id, current_tick, evicted->origin_mem_id);
    }
}

// ============================================================================
// dispatch_cognition — pick the single event for villager v this tick and resolve
// it inline (strict sequential per Gemini [052]). Priority (R2-resolution):
//   1 survival reflex  2 hearsay(neighbour)  3 dream(lonely+cooldown)  4 action
// ============================================================================
void WorldState::dispatch_cognition(VillagerID v) {
    std::vector<VillagerID> nbrs = neighbours(v);

    Env env;
    env.holding_food = holding_food[v] > 0;
    // Run 3 Fix A: real ground-food model. This is a verb-selection HINT only -- resolver.h's
    // FLOOR/valid_in_env/biological_urge already read (holding_food || food_in_reach) with no
    // changes needed there. The authoritative, re-checked tile consumption happens in
    // apply_task's EAT case at fold_tick, not here (see that comment for why).
    env.food_in_reach = nearest_available_food_tile(v, current_tick) >= 0;
    env.neighbour_present = !nbrs.empty();

    // Cognition seed for this event (consumes the per-villager cognition stream).
    uint32_t r = pcg32_random_r(&pcg32_cognition_state[v]);
    uint64_t cseed = splitmix64_avalanche(((uint64_t)r << 16) ^ ((uint64_t)v << 32) ^ current_tick);

    // Run 3 Fix A: a starving villager standing on/adjacent to an available tile must be
    // forced down the ACTION path (same as one already holding food) -- without this, a
    // critical villager in reach of ground food but not holding any could still get routed to
    // DREAM/HEARSAY instead of EAT.
    bool survival = (needs[v].hunger <= HUNGER_CRIT && (holding_food[v] || env.food_in_reach));

    // §B1 GROUNDED_FLOOR: every GROUNDED_FLOOR_MODth cognition turn is forced down the
    // ACTION path (25% at MOD=4), so firsthand experience isn't starved by dream/hearsay
    // priority on the dense grid. Dispatch ordinal k derives from current_tick (this
    // villager dispatches at ticks v, v+100, v+200, ... -- k = 0, 1, 2, ...), not from any
    // RNG draw, so it doesn't touch stream consumption order. Survival still overrides it.
    // (42% was considered, for Hitchhiker's sake. The towel stays packed. — Oji, 07-09)
    const uint64_t k = (current_tick - v) / MAX_VILLAGERS;
    const bool force_action = ((k % GROUNDED_FLOOR_MOD) == GROUNDED_FLOOR_MOD - 1);

    // Dream when cooldown has passed AND the villager is lonely (no neighbour) OR a 1-in-6
    // cognition roll hits — so dreams surface even on the dense grid, without starving hearsay.
    bool can_dream   = !force_action && (current_tick > last_dream_tick[v] + 100) && (nbrs.empty() || (r % 6 == 0));
    bool can_hearsay = !force_action && !nbrs.empty();
    // Fix E (V3, flag-gated): shy villagers sometimes skip a hearsay turn (falls through to
    // ACTION). Hash roll, no RNG stream.
    if (can_hearsay && v3_flags().fixE &&
        v3_roll(v, current_tick, 0xE3) < SHY_SKIP_PCT[genomes[v].sociability & 3])
        can_hearsay = false;

    DeferredTask t;
    t.villager_id = v;
    t.task_seq_id = task_seq_counter++;
    t.birth_tick  = current_tick;
    t.mem_id      = next_mem_id++;

    int32_t hunger_snap = needs[v].hunger, social_snap = needs[v].social, safety_snap = needs[v].safety;

    // ---- 2. DREAM (cooldown + lonely-or-roll) — checked before hearsay so it isn't starved. ----
    if (!survival && can_dream) {
        // §Run 3 Fix F: recombine the villager's most SALIENT memories, not its most recent
        // (the old backward-walk-from-.all() picked strictly-newest-3 regardless of
        // importance). top_salient's comparator is a strict total order (effective_importance
        // desc, mem_id desc) so this stays deterministic across identical stores.
        std::vector<std::string> frags;
        for (const auto* m : stores[v].top_salient(current_tick, 3)) frags.push_back(m->text);
        if (!frags.empty()) {
            t.kind          = TaskKind::DREAM;
            t.mtype         = MemType::DREAM;
            t.target        = v;
            t.origin_mem_id = t.mem_id;                    // self-origin: a dream is a new belief
            t.fold_tick     = current_tick + 20;
            t.text          = bridge->dream(v, frags, trait_prose(genomes[v]), cseed); // §B2
            t.importance    = importance(MemType::DREAM, 0, lowest_need(v), t.mem_id, v, current_tick);
            last_dream_tick[v] = current_tick;
            if (db) {
                std::string frag_blob; for (const auto& f : frags) frag_blob += f;
                db->log_cognition(run_id, v, current_tick, hex64(fnv64_text(frag_blob)), t.text,
                                  "DREAM", word_count(t.text), genomes[v].pack(),
                                  hunger_snap, social_snap, safety_snap, cseed);
            }
            async_queue.push_back(std::move(t));
            return;
        }
        // nothing to dream about yet -> fall through
    }
    // ---- 3. HEARSAY ----
    if (!survival && can_hearsay) {
        // R1: draw always, index into the ascending-id adjacency list.
        uint32_t pick = (uint32_t)pcg32_random_bounded_r(&pcg32_cognition_state[v], (int32_t)nbrs.size());
        VillagerID src = nbrs[pick];
        const MemoryEntry* m = stores[src].most_salient(current_tick);
        if (m) {
            // §B3: bump fatigue on the memory just selected -- in-place mutation via mem_id
            // lookup, doesn't touch/invalidate `m` (see cognitive_store.h note_retold()).
            stores[src].note_retold(m->mem_id);
            // MSG_062 §2: degrade the heard memory -> two-segment retell -> forced novelty.
            // hearsay_hop is the shared engine/gate path (no logic the gate can't see).
            RetellResult rr = hearsay_hop(*bridge, v, *m, genomes[v], current_tick, cseed, &coined_words);
            t.kind          = TaskKind::HEARSAY;
            t.mtype         = MemType::HEARSAY;
            t.target        = src;                          // actor_id = source of the gossip
            t.source_depth  = (uint8_t)(m->source_depth + 1);
            t.origin_mem_id = m->origin_mem_id;             // inherit the belief-lineage root
            t.fold_tick     = current_tick + 5;
            t.text          = rr.out_text;
            t.importance    = importance(MemType::HEARSAY, t.source_depth, lowest_need(v),
                                         t.mem_id, v, current_tick);
            if (db) {
                // Re-derive the degraded text the listener actually worked from (pure function
                // of heard/tick, no RNG — safe to call again here purely for the delta metric).
                // Same coined_words set as hearsay_hop's internal degrade() call (§B6-1) --
                // otherwise this logged delta wouldn't reflect what was actually masked.
                const MemoryEntry hv = heard_view(*m);
                std::string degraded = degrade(hv, current_tick, &coined_words);
                int delta = content_word_delta(degraded, rr.out_text);
                db->log_hearsay_chain(run_id, t.origin_mem_id, t.origin_mem_id, t.source_depth,
                                      src, v, genomes[src].pack(), genomes[v].pack(),
                                      hv.text, rr.out_text, delta, current_tick);
                db->log_cognition(run_id, v, current_tick, hex64(fnv64_text(degraded)), rr.out_text,
                                  "HEARSAY", word_count(rr.out_text), genomes[v].pack(),
                                  hunger_snap, social_snap, safety_snap, cseed);
            }
            async_queue.push_back(std::move(t));
            return;
        }
        // neighbour has nothing to say yet -> fall through to ACTION
    }

    // ---- 4. ACTION (default + survival path): free thought -> intent -> hybrid resolver. ----
    PerceptionContext ctx = build_perception(v, nbrs, env);
    Cognition c = bridge->infer(v, ctx, cseed);
    // Fix E (V3, flag-gated): genome biases applied by the hidden hands, after the LLM thought is
    // resolved to a verb. Probabilistic (hash roll), never a hard rule.
    Verb verb = c.verb;
    if (v3_flags().fixE && !nbrs.empty()) {
        if ((verb == Verb::MOVE_TO || verb == Verb::WAIT) && holding_food[v] > 0 &&
            needs[v].hunger > GIVE_COMFORT_HUNGER &&
            v3_roll(v, current_tick, 0xE1) < GIVE_BIAS_PCT[genomes[v].generosity & 3])
            verb = Verb::GIVE;
        else if (verb == Verb::MOVE_TO &&
                 v3_roll(v, current_tick, 0xE5) < SPEAK_UPGRADE_PCT[genomes[v].sociability & 3])
            verb = Verb::SPEAK;
    }
    t.kind          = TaskKind::ACTION;
    t.mtype         = MemType::EXPERIENCE;
    t.verb          = verb;
    t.target        = v;
    t.origin_mem_id = t.mem_id;                             // self-origin: a firsthand experience
    if ((verb == Verb::GIVE || verb == Verb::SPEAK) && !nbrs.empty()) {
        uint32_t pick = (uint32_t)pcg32_random_bounded_r(&pcg32_cognition_state[v], (int32_t)nbrs.size());
        t.target = nbrs[pick];
    }
    t.fold_tick  = current_tick + 5;
    t.text       = c.thought;
    t.importance = importance(MemType::EXPERIENCE, 0, lowest_need(v), t.mem_id, v, current_tick);
    if (db) {
        db->log_cognition(run_id, v, current_tick, hex64(fnv64_text(ctx.situation)), c.thought,
                          verb_name(verb), word_count(c.thought), genomes[v].pack(),
                          hunger_snap, social_snap, safety_snap, cseed);
    }
    async_queue.push_back(std::move(t));
}

// ============================================================================
// apply_task — physical effect (ACTION) + store the memory + persist it.
// ============================================================================
void WorldState::apply_task(const DeferredTask& t) {
    if (t.kind == TaskKind::ACTION) {
        switch (t.verb) {
            case Verb::EAT:
                if (holding_food[t.villager_id]) {
                    needs[t.villager_id].hunger =
                        std::min(FIXED_POINT_ONE, needs[t.villager_id].hunger + 40000);
                    holding_food[t.villager_id]--; // count (0/1 unless Fix G); consumes one unit
                } else {
                    // Run 3 Fix A: ground-eat path. Re-checked HERE at apply/fold_tick time,
                    // never trusted from dispatch-time env.food_in_reach -- that was only a
                    // hint for verb selection. Another villager's apply_task earlier in this
                    // same tick's strict (villager_id, fold_tick, task_seq_id) order may have
                    // already consumed the tile this one was aiming for; nearest_available_
                    // food_tile re-derives fresh against live regrow_tick state, so a second
                    // claimant simply finds nothing available and falls through as a no-op --
                    // same as any other resolved-but-now-invalid action, never mints food from
                    // an already-consumed tile. Safe to recompute position here: this villager
                    // dispatches (and thus can MOVE_TO) only once per MAX_VILLAGERS ticks, so
                    // its own position is stable across its own dispatch-to-apply gap.
                    int tile = nearest_available_food_tile(t.villager_id, current_tick);
                    if (tile >= 0) {
                        needs[t.villager_id].hunger =
                            std::min(FIXED_POINT_ONE, needs[t.villager_id].hunger + 40000);
                        food_tile_regrow_tick[tile] = current_tick + FOOD_REGROW_PERIOD;
                    }
                }
                break;
            case Verb::MOVE_TO: {
                int dir = pcg32_random_bounded_r(&pcg32_physics_state[t.villager_id], 8);
                static const int dx[8] = {-1, -1, -1,  0, 0,  1, 1, 1};
                static const int dy[8] = {-1,  0,  1, -1, 1, -1, 0, 1};
                int nx = (int)pos_x[t.villager_id] + dx[dir];
                int ny = (int)pos_y[t.villager_id] + dy[dir];
                nx = std::min(std::max(nx, 0), GRID_W - 1);
                ny = std::min(std::max(ny, 0), GRID_H - 1);
                pos_x[t.villager_id] = (uint16_t)nx;
                pos_y[t.villager_id] = (uint16_t)ny;
                // Fix G (V3, flag-gated): passive pocketing. Deterministic, zero RNG. A villager
                // under the carry cap and not critically hungry (a critical one eats directly via
                // the FLOOR path) who lands on/adjacent to an available tile pockets one unit and
                // the tile starts regrowing. Re-derives the tile fresh against live regrow state.
                if (v3_flags().fixG && holding_food[t.villager_id] < FOOD_CARRY_CAP &&
                    needs[t.villager_id].hunger > HUNGER_CRIT) {
                    int tile = nearest_available_food_tile(t.villager_id, current_tick);
                    if (tile >= 0) {
                        holding_food[t.villager_id]++;
                        food_tile_regrow_tick[tile] = current_tick + FOOD_REGROW_PERIOD;
                    }
                }
                break;
            }
            case Verb::GIVE:
                if (holding_food[t.villager_id] && t.target != t.villager_id) {
                    bool moved = false;
                    if (!v3_flags().fixG) {            // pre-V3 behavior, exactly (0/1 bool semantics)
                        holding_food[t.villager_id] = 0;
                        holding_food[t.target] = 1;
                        moved = true;
                    } else if (holding_food[t.target] < FOOD_CARRY_CAP) {
                        holding_food[t.villager_id]--;
                        holding_food[t.target]++;
                        moved = true;
                    }
                    if (moved) {
                        needs[t.villager_id].social = std::min(FIXED_POINT_ONE, needs[t.villager_id].social + 20000);
                        needs[t.target].social      = std::min(FIXED_POINT_ONE, needs[t.target].social + 20000);
                    }
                }
                break;
            case Verb::SPEAK:
                needs[t.villager_id].social = std::min(FIXED_POINT_ONE, needs[t.villager_id].social + 15000);
                if (t.target != t.villager_id)
                    needs[t.target].social = std::min(FIXED_POINT_ONE, needs[t.target].social + 10000);
                break;
            case Verb::WAIT:
            default: break;
        }
    } else if (t.kind == TaskKind::DREAM) {
        // Run 3 Fix B: isolated villagers' only reachable social-recovery path -- SPEAK/HEARSAY
        // both require a neighbour, and Finding 6 measured DREAM as the dominant fallback when
        // none exists. Small and passive (a dream isn't real company); lives in apply_task like
        // every other need mutation, not at dispatch time -- dispatch_cognition's social_snap is
        // captured before the DREAM branch runs, so bumping social there would log a stale value.
        needs[t.villager_id].social =
            std::min(FIXED_POINT_ONE, needs[t.villager_id].social + DREAM_SOCIAL_RECOVERY);
    }

    // Store in the actor's own store (for HEARSAY, the listener v remembers the gossip).
    MemoryEntry e;
    e.mem_id        = t.mem_id;
    e.tick          = t.birth_tick;
    e.actor_id      = (t.kind == TaskKind::HEARSAY) ? t.target : t.villager_id;
    e.importance    = t.importance;
    e.type          = t.mtype;
    e.source_depth  = t.source_depth;
    e.origin_mem_id = t.origin_mem_id;
    e.text          = t.text;
    std::optional<MemoryEntry> evicted = stores[t.villager_id].add(e, current_tick);
    if (db) {
        db->persist_memory(run_id, t.villager_id, e);
        db->log_belief_birth(run_id, e.mem_id, e.type, e.tick, e.importance, e.source_depth,
                             fnv64_text(e.text));
        if (evicted) db->mark_belief_death(run_id, evicted->mem_id, current_tick, evicted->origin_mem_id);
    }

    // ---- Coinage harvest: flag free-generation tokens absent from the system dictionary
    // AND surviving the §B5 inflection/fragment filter (coinage.h::coined_terms). First
    // coiner wins; the term then rides hearsay/dream/action text naturally. Adoption
    // (a DIFFERENT villager's text reusing an already-coined term, credited once each) feeds
    // CoinageSpread — observational for DISPATCH/RNG (still true: nothing here consumes a
    // stream draw or changes what runs next tick). §B6-2 (QA-approved, packet 102 item 4)
    // deliberately changes the other half of that old claim: `coined_words` now ALSO feeds
    // back into generated TEXT via distortion_word() (degradation.h) -- a hash-picked,
    // RNG-free read of a set that's itself a pure function of run history, so determinism
    // is unaffected, but "coinage never influences anything downstream" is no longer true.
    // That feedback loop -- a culture mutating itself via its own invented words -- IS the
    // thesis (Research Dossier §B), not a smuggled side-channel. ----
    for (const auto& term : coined_terms(t.text)) {
        if (coined_words.insert(term).second) {
            CoinageOrigin origin;
            origin.coiner = t.villager_id;
            origin.coiner_genome = genomes[t.villager_id].pack();
            origin.birth_tick = t.birth_tick;
            coinage_origin[term] = origin;
            term_adopters[term].insert(t.villager_id);
            if (db) db->register_coinage(run_id, term, t.villager_id, t.birth_tick);
        } else if (term_adopters[term].insert(t.villager_id).second && db) {
            const CoinageOrigin& origin = coinage_origin[term];
            const char* ctx = (t.kind == TaskKind::HEARSAY) ? "hearsay"
                            : (t.kind == TaskKind::DREAM)   ? "dream" : "speech";
            db->log_coinage_adoption(run_id, term, origin.coiner, origin.coiner_genome,
                                     origin.birth_tick, t.villager_id, t.birth_tick, ctx);
        }
    }
}

// ============================================================================
// neighbours — Chebyshev radius 1 (8-neighbourhood), ascending villager_id.
// ============================================================================
std::vector<VillagerID> WorldState::neighbours(VillagerID v) const {
    std::vector<VillagerID> r;
    int vx = pos_x[v], vy = pos_y[v];
    for (uint32_t i = 0; i < MAX_VILLAGERS; ++i) {
        if (i == v) continue;
        int dx = std::abs((int)pos_x[i] - vx);
        int dy = std::abs((int)pos_y[i] - vy);
        if (std::max(dx, dy) <= 1) r.push_back(i);
    }
    return r;
}

// ============================================================================
// build_perception — render real state into a grounded 2nd-person situation.
// ============================================================================
PerceptionContext WorldState::build_perception(VillagerID v,
                                               const std::vector<VillagerID>& nbrs,
                                               const Env& env) const {
    PerceptionContext ctx;
    ctx.needs = needs[v];
    ctx.env = env;

    const Genome& g = genomes[v];
    std::ostringstream s;
    s << trait_prose(g);  // §B2: single source of truth, shared with retell()/dream() now
    if (needs[v].hunger < 30000)      s << "You are very hungry. ";
    else if (needs[v].hunger < 60000) s << "You feel peckish. ";
    if (needs[v].social < 30000)      s << "You feel painfully lonely. ";
    if (needs[v].safety < 30000)      s << "You feel afraid and on edge. ";
    if (env.holding_food)             s << "You are holding some food. ";
    // §C1: only reaches ACTION-path prompts (build_perception), same scope as trait_prose
    // before B2 widened persona to retell/dream -- famine isn't threaded further here, the
    // plan only asked for this one line.
    if (active_event == VillageEvent::FAMINE) s << "A famine grips the village; food is scarce. ";
    if (!nbrs.empty()) {
        s << "Nearby stand " << nbrs.size() << " other thronglet" << (nbrs.size() > 1 ? "s" : "") << " (";
        for (size_t k = 0; k < nbrs.size(); ++k) { if (k) s << ", "; s << "villager " << nbrs[k]; }
        s << "). ";
    } else {
        s << "You are alone here. ";
    }
    if (v3_flags().stone && std::max(std::abs((int)STONE_X - (int)pos_x[v]), std::abs((int)STONE_Y - (int)pos_y[v])) <= 2) {
        if (const char* st = stone_text(v3_flags().stone)) s << "An old stone stands here, carved with words: \"" << st << "\" ";
        else s << "A smooth, blank stone stands here. ";
    }
    if (v3_flags().fixRecord) {   // V4 RECORD: newest marker within Chebyshev r<=2, injected verbatim
        for (size_t gi = graves.size(); gi-- > 0; ) {
            const Grave& gr = graves[gi];
            if (std::max(std::abs((int)gr.x - (int)pos_x[v]), std::abs((int)gr.y - (int)pos_y[v])) <= 2) {
                s << "A weathered marker stands here, scratched with words: " << gr.text << " ";
                break;
            }
        }
    }
    s << "Think about your situation.";
    ctx.situation = s.str();
    return ctx;
}

} // namespace tbv
