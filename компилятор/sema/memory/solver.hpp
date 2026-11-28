#pragma once

#include "sema/memory/body.hpp"
#include "sema/report.hpp"

#include <map>
#include <optional>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

namespace splav::memory
{

class RegionTable
{
public:
    const Constraint* find(Region* region) const;
    bool contains(Region* region) const;
    void set(Region* region, const Constraint* constraint);
    const std::vector<std::pair<Region*, const Constraint*>>& entries() const;

private:
    std::vector<std::pair<Region*, const Constraint*>> items;
    std::unordered_map<Region*, size_t> index;
};

class Bounds
{
public:
    RegionTable& at(Region* region);
    RegionTable* find(Region* region);
    const std::vector<Region*>& keys() const;

private:
    std::unordered_map<Region*, RegionTable> tables;
    std::vector<Region*> order;
};

class Solver
{
public:
    Solver(Analysis& analysis, Findings& findings);

    std::vector<Contract> run();

private:
    using Bits = std::vector<uint64_t>;
    using State = std::map<uint64_t, uint8_t>;

    void error(Site site, uint16_t code, std::string message, std::vector<Note> notes = {});
    std::string firstLine(const Site& site) const;
    std::string say(std::string_view russian, std::string_view english) const;
    std::string nameOf(const Region* named) const;
    void liveness();
    void regionValues();
    void bounds();
    std::vector<const Constraint*> chain(Region* from, Region* to);
    bool knownFact(Region* large, Region* small);
    std::optional<bool> statically(Region* large, Region* small);
    bool own(Region* region) const;
    void checkStatic();
    void reportStatic(Region* large, Region* small, const std::vector<const Constraint*>& path, const Constraint* main);
    std::optional<std::pair<Binding*, std::vector<const Constraint*>>> culprit(Region* region, size_t at);
    Point* nextUse(Binding* binding, size_t from);
    void checkEnds();
    void checkEnd(Region* region, const std::vector<size_t>& ends, uint16_t code);
    void checkConflicts();
    void reportConflict(Point* at, Region* loan);
    void checkBranches();
    void linearity();
    void checkMerge(Point* at, const std::vector<std::optional<State>>& outputs, std::set<uint64_t>& reported,
        std::map<uint64_t, std::set<size_t>>& moves);
    State step(Point* at, State state, std::map<uint64_t, std::set<size_t>>& moves, std::set<uint64_t>& reported,
        bool checking);
    void reportUnconsumed(Point* at, Binding* binding);
    std::optional<std::string> consumer(const TypePtr& type);
    bool inValues(Region* region, size_t at) const;
    Binding* bindingOf(uint64_t number) const;

    Analysis& analysis;
    Findings& findings;
    std::vector<Point*>& points;
    std::vector<Contract> contract;
    std::set<Region*> failed;
    std::vector<std::set<Binding*>> uses;
    std::vector<std::set<Binding*>> definitions;
    std::unordered_map<Binding*, std::set<size_t>> alive;
    std::unordered_map<Region*, Bits> values;
    Bounds lower;
    Bounds upper;
    std::unordered_map<uint64_t, Binding*> byNumber;
};

std::vector<Report> reportsFor(const Findings& findings, Unit* unit);

}
