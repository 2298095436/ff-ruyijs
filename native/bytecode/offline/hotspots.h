#pragma once

#include "scan.h"

namespace ruyijs::bytecode::offline {

class Hotspots : public All {
  struct Branch {
    uint32_t stream, script, source, pc;
    const Opcode* op;
    uint64_t hits = 0;
    std::vector<std::pair<uint32_t, uint64_t>> targets;
    double entropy = 0, score = 0;

    void edge(uint32_t pc) {
      for (auto& [target, count] : targets) {
        if (target == pc) { ++count; return; }
      }
      targets.emplace_back(pc, 1);
    }
  };
  std::vector<Branch> branches_{{}};

 public:
  void record(const Event& e) {
    if (e.record.kind != Kind::Op) return;
    auto& f = *e.frame;
    auto& prior = f.prior;
    if (prior) {
      branches_[prior].edge(f.pc);
      prior = 0;
    }
    if (!e.opcode->branch) return;
    auto [it, fresh] = f.entry->branches.try_emplace(f.pc, branches_.size());
    if (fresh)
      branches_.push_back({e.stream->id, f.script, f.entry->source, f.pc, e.opcode, 0, {}});
    prior = it->second;
    ++branches_[prior].hits;
  }

  Data encode() const {
    Data out;
    for (auto& b : branches_) {
      if (b.targets.size() < 2) continue;
      append(out, b.stream);
      append(out, b.script);
      append(out, b.pc);
      append(out, b.hits);
      append(out, uint32_t(b.targets.size()));
      for (auto [pc, count] : b.targets) {
        append(out, pc);
        append(out, count);
      }
    }
    return out;
  }

  void decode(Trace& t, Bytes data) {
    if (data.empty()) return;
    Cursor c(data);
    while (c.left()) {
      auto sid = c.get<uint32_t>(), script = c.get<uint32_t>(), pc = c.get<uint32_t>();
      auto& s = t.streams.at(sid);
      auto& entry = s.script(script);
      auto hits = c.get<uint64_t>();
      auto n = c.get<uint32_t>();
      require(n >= 2 && n <= c.left() / 12 && pc < entry.size, "invalid branch site");
      auto& op = s.dict[entry.code.at(pc)];
      require(op.branch, "invalid indexed branch");
      branches_.push_back({sid, script, entry.source, pc, &op, hits, {}});
      auto& targets = branches_.back().targets;
      for (uint32_t i = 0; i < n; ++i) {
        auto target = c.get<uint32_t>();
        auto count = c.get<uint64_t>();
        require(count && count <= hits && target < entry.size, "invalid branch target");
        hits -= count;
        targets.emplace_back(target, count);
      }
    }
  }

  string result(uint64_t minHits, uint64_t limit) {
    std::vector<Branch*> ranked;
    for (auto& site : branches_) {
      if (site.hits < minHits || site.targets.size() < 2) continue;
      uint64_t total = 0;
      for (auto [pc, n] : site.targets) total += n;
      double entropy = 0;
      for (auto [pc, n] : site.targets) {
        double p = double(n) / total;
        entropy -= p * std::log2(p);
      }
      site.entropy = std::round(entropy * 100000) / 100000;
      site.score = std::round(entropy * total * 1000) / 1000;
      std::stable_sort(site.targets.begin(), site.targets.end(),
                       [](auto& a, auto& b) { return a.second > b.second; });
      ranked.push_back(&site);
    }
    std::stable_sort(ranked.begin(), ranked.end(),
                     [](auto a, auto b) { return a->score > b->score; });
    Json j;
    j.raw("[");
    for (size_t i = 0; i < std::min<uint64_t>(ranked.size(), limit); ++i) {
      auto& b = *ranked[i];
      j.comma(i).raw("{\"stream\":").num(b.stream).raw(",\"script\":").num(b.script)
          .raw(",\"pc\":").num(b.pc).raw(",\"op\":").str(b.op->name)
          .raw(",\"source\":").num(b.source).raw(",\"hits\":").num(b.hits)
          .raw(",\"targets\":{");
      bool comma = false;
      for (auto [pc, n] : b.targets) {
        j.comma(comma).raw("\"").num(pc).raw("\":").num(n);
        comma = true;
      }
      j.raw("},\"entropy\":").num(b.entropy).raw(",\"score\":").num(b.score).raw("}");
    }
    j.raw("]");
    return std::move(j.data);
  }
};

}  // namespace ruyijs::bytecode::offline
