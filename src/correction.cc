#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#ifndef __clang__
#pragma GCC diagnostic ignored "-Wclass-memaccess"
#endif
#include <rapidjson/document.h>
#pragma GCC diagnostic pop
#include <rapidjson/filereadstream.h>
#include <rapidjson/error/en.h>
#include <optional>
#include <algorithm>
#include <deque>
#include <stdexcept>
#include <cmath>
#include <cstdlib> // std::abort
#include <cstring> // std::memcpy
#include <random>
#include "correction.h"
#define XXH_INLINE_ALL 1
#include "xxhash.h"
#include "pcg_random.hpp"
#if __has_include(<zlib.h>)
#include <zlib.h>
#include "gzfilereadstream.h"
#define WITH_ZLIB 1
#endif
#include "correction_detail.h"

using namespace correction;

namespace {
  //! helper function for parsing flow behavior from string
  detail::FlowBehavior parse_flow_behavior(const rapidjson::Value& flowbehavior) {
    if ( flowbehavior == "clamp" ) {
      return detail::FlowBehavior::clamp;
    }
    else if ( flowbehavior == "error" ) {
      return detail::FlowBehavior::error;
    }
    else if ( flowbehavior == "wrap" ) {
      return detail::FlowBehavior::wrap;
    }
    else {
      return detail::FlowBehavior::value;
    }
  }

  void throw_parse_error(const rapidjson::ParseResult& result) {
    throw std::runtime_error(
        std::string("JSON parse error: ") + rapidjson::GetParseError_En(result.Code())
        + " at offset " + std::to_string(result.Offset())
        );
  }

  //! Parse a JSON document from an in-memory string, requiring the top-level value to be an object
  rapidjson::Document parse_json_object(const char * data, const char * what) {
    rapidjson::Document json;
    rapidjson::ParseResult ok = json.Parse<rapidjson::kParseNanAndInfFlag>(data);
    if (!ok) { throw_parse_error(ok); }
    if ( ! json.IsObject() ) { throw std::runtime_error(std::string("Expected ") + what + " object"); }
    return json;
  }

  //! Read a JSON array of numbers into a vector, rejecting anything else
  std::vector<double> parse_number_array(const rapidjson::Value::ConstArray& items, const char * what) {
    std::vector<double> out;
    out.reserve(items.Size());
    for (const auto& item : items) {
      if ( ! item.IsNumber() ) {
        throw std::runtime_error(std::string("Expected number in ") + what);
      }
      out.push_back(item.GetDouble());
    }
    return out;
  }

  //! Look up an input variable by a JSON value that must be a string
  size_t find_input_index(const rapidjson::Value& name, const std::vector<Variable>& inputs, const char * what) {
    if ( ! name.IsString() ) {
      throw std::runtime_error(std::string("Expected string for ") + what);
    }
    return detail::find_input_index(std::string_view(name.GetString(), name.GetStringLength()), inputs);
  }

  Content resolve_content(const rapidjson::Value& json, const Correction& context) {
    if ( json.IsNumber() ) { return json.GetDouble(); }
    else if ( json.IsObject() && json.HasMember("nodetype") ) {
      auto obj = JSONObject(json.GetObject());
      auto type = obj.getRequired<std::string_view>("nodetype");
      if ( type == "binning" ) { return Binning(obj, context); }
      else if ( type == "multibinning" ) { return MultiBinning(obj, context); }
      else if ( type == "category" ) { return Category(obj, context); }
      else if ( type == "formula" ) { return Formula(obj, context); }
      else if ( type == "formularef" ) { return FormulaRef(obj, context); }
      else if ( type == "transform" ) { return Transform(obj, context); }
      else if ( type == "hashprng" ) { return HashPRNG(obj, context); }
      else if ( type == "lwtnn") { return LWTNN(obj, context); }
      else { throw std::runtime_error("Unrecognized Content object nodetype"); }
    }
    throw std::runtime_error("Invalid Content node type");
  }

  struct node_evaluate {
    double operator() (double node) { return node; }

    template <class Node>
    double operator() (const Node &node) {
      return node.evaluate(values);
    }

    const std::vector<Variable::Type>& values;
  };

  // Per-thread scratch storage for Transform::evaluate.
  // Depth indexing keeps nested Transform evaluations re-entrant-safe.
  class TransformScratch {
  public:
    explicit TransformScratch(const std::vector<Variable::Type>& values):
      slot_(acquire_slot())
    {
      slot_ = values;
    }

    ~TransformScratch() {
      release_slot();
    }

    std::vector<Variable::Type>& values() {
      return slot_;
    }

  private:
    static std::vector<Variable::Type>& acquire_slot() {
      if (depth_ == slots_.size()) {
        slots_.emplace_back();
      }
      return slots_[depth_++];
    }

    static void release_slot() {
      depth_--;
    }

    std::vector<Variable::Type>& slot_;
    static thread_local std::deque<std::vector<Variable::Type>> slots_;
    static thread_local std::size_t depth_;
  };

  thread_local std::deque<std::vector<Variable::Type>> TransformScratch::slots_;
  thread_local std::size_t TransformScratch::depth_ = 0;

  std::size_t find_bin_idx(const Variable::Type& value_variant,
                           const detail::EdgesType &bins_,
                           const detail::FlowBehavior &flow,
                           std::size_t variableIdx,
                           const char *name)
  {
    double value = std::visit([](auto&& arg) -> double {
      using T = std::decay_t<decltype(arg)>;
      if constexpr (std::is_same_v<T, int64_t>) return static_cast<double>(arg);
      else if constexpr (std::is_same_v<T, double>) return arg;
      else throw std::logic_error("I should not have ever seen a string");
      }, value_variant);
    if ( auto *bins = std::get_if<detail::UniformBins>(&bins_) ) { // uniform binning
      if (value < bins->low || value >= bins->high) {
        switch (flow) {
          case detail::FlowBehavior::value:
            return bins->n; // the default value is stored at the end of the content array, after the last bin
          case detail::FlowBehavior::clamp:
            return value < bins->low ? 0 : bins->n - 1; // assuming we always have at least 1 bin
          case detail::FlowBehavior::wrap:
            break;
          case detail::FlowBehavior::error:
            const std::string belowOrAbove = value < bins->low ? "below" : "above";
            auto msg = "Index " + belowOrAbove + " bounds in " + name + " for input argument " + std::to_string(variableIdx) + " value: " + std::to_string(value);
            throw std::runtime_error(std::move(msg));
        }
      }

      double norm_value = ((value - bins->low) / (bins->high - bins->low));
      if (flow == detail::FlowBehavior::wrap && (value < bins->low || value >= bins->high)) {
        norm_value -= std::floor(norm_value);
      }
      // norm_value is in [0, 1) mathematically, but floating point rounding can
      // produce exactly 1.0 for values just below the upper edge (or after wrapping),
      // which would alias the default-value slot at index n
      return std::min<std::size_t>(bins->n * norm_value, bins->n - 1);
    }

    // otherwise we have non-uniform binning
    using namespace std::string_literals;
    const auto& bins = std::get<detail::NonUniformBins>(bins_);
    if ( flow == detail::FlowBehavior::wrap ) {
      double low = bins[0];
      double high = bins[bins.size() - 1];
      double norm_value = (value - low) / (high - low);
      norm_value -= std::floor(norm_value);
      // mathematically in [low, high), but rounding can land exactly on high,
      // in which case the overflow handling below clamps into the last bin
      value = low + norm_value * (high - low);
    }

    // branchless binary search, equivalent to std::upper_bound
    auto it = std::begin(bins);
    auto len = bins.size();
    while ( len > 1 ) {
      const auto half = len / 2;
      it = (value < it[half]) ? it : it + half;
      len -= half;
    }
    if ( len == 1 && !(value < *it) ) ++it;
    if ( it == std::begin(bins) ) { // underflow
      if ( flow == detail::FlowBehavior::value ) {
        return bins.size() - 1; // the default value is stored at the end of the content array, after the last bin
      }
      else if ( flow == detail::FlowBehavior::error ) {
        throw std::runtime_error("Index below bounds in "s + name + " for input argument " + std::to_string(variableIdx) + " value: " + std::to_string(value));
      }
      else { // clamp (or wrap, which cannot underflow after rewrapping above)
        it++;
      }
    }
    else if ( it == std::end(bins) ) { // overflow
      if ( flow == detail::FlowBehavior::value ) {
        return bins.size() - 1;
      }
      else if ( flow == detail::FlowBehavior::error ) {
        throw std::runtime_error("Index above bounds in "s + name + " for input argument " + std::to_string(variableIdx) + " value: " + std::to_string(value));
      }
      else { // clamp, or wrap where rounding landed exactly on the upper edge
        it--;
      }
    }

    // -1 because upper_bound returns the edge _after_ the bin we are interested in
    const std::size_t binIdx = std::distance(std::begin(bins), it) - 1;
    return binIdx;
  }

  double parse_edge(const rapidjson::Value& edge) {
    if ( edge.IsNumber() ) {
      return edge.GetDouble();
    } else if ( edge.IsString() ) {
      std::string_view str(edge.GetString(), edge.GetStringLength());
      if ((str == "inf") || (str == "+inf")) return std::numeric_limits<double>::infinity();
      else if (str == "-inf") return -std::numeric_limits<double>::infinity();
    }
    throw std::runtime_error("Invalid edge type");
  }

  std::vector<double> parse_bin_edges(const rapidjson::Value::ConstArray& edges) {
    std::vector<double> result;
    result.reserve(edges.Size());
    for (const auto& edge : edges) {
      double val = parse_edge(edge);
      if ( result.size() > 0 && result.back() >= val ) {
        throw std::runtime_error("binning edges are not monotone increasing");
      }
      result.push_back(val);
    }
    return result;
  }
} // end of anonymous namespace

Variable::Variable(const JSONObject& json) :
  name_(json.getRequired<const char *>("name")),
  description_(json.getOptional<const char*>("description").value_or(""))
{
  auto type = json.getRequired<std::string_view>("type");
  if (type == "string") { type_ = VarType::string; }
  else if (type == "int") { type_ = VarType::integer; }
  else if (type == "real") { type_ = VarType::real; }
  else { throw std::runtime_error("Unrecognized variable type"); }
}

std::string Variable::typeStr() const {
  if ( type_ == VarType::string ) { return "string"; }
  else if ( type_ == VarType::integer ) { return "int"; }
  else if ( type_ == VarType::real ) { return "real"; }
  return "";
}

void Variable::validate(const Type& t) const {
  if ( std::holds_alternative<std::string>(t) ) {
    if ( type_ != VarType::string ) {
      throw std::runtime_error("Input " + name() + " has wrong type: got string expected " + typeStr());
    }
  }
  else if ( std::holds_alternative<int64_t>(t) ) {
    if ( type_ != VarType::integer ) {
      throw std::runtime_error("Input " + name() + " has wrong type: got int expected " + typeStr());
    }
  }
  else if ( std::holds_alternative<double>(t) ) {
    if ( type_ != VarType::real ) {
      throw std::runtime_error("Input " + name() + " has wrong type: got real-valued expected " + typeStr());
    }
  }
}

Variable Variable::from_string(const char * data) {
  return Variable(parse_json_object(data, "Variable"));
}

Formula::Formula(const JSONObject& json, const Correction& context, bool generic)
  : Formula(json, context.inputs(), generic) {}

Formula::Formula(const JSONObject& json, const std::vector<Variable>& inputs, bool generic) :
  expression_(json.getRequired<const char *>("expression")),
  generic_(generic)
{
  auto parser_type = json.getRequired<std::string_view>("parser");
  if (parser_type == "TFormula") { type_ = FormulaAst::ParserType::TFormula; }
  else if (parser_type == "numexpr") {
    type_ = FormulaAst::ParserType::numexpr;
    throw std::runtime_error("numexpr formula parser is not yet supported");
  }
  else { throw std::runtime_error("Unrecognized formula parser type"); }

  std::vector<size_t> variableIdx;
  for (const auto& item : json.getRequired<rapidjson::Value::ConstArray>("variables")) {
    auto idx = find_input_index(item, inputs, "Formula variable name");
    if ( inputs[idx].type() != Variable::VarType::real ) {
      throw std::runtime_error("Formulas only accept real-valued inputs, got type "
          + inputs[idx].typeStr() + " for variable " + inputs[idx].name());
    }
    variableIdx.push_back(idx);
  }

  std::vector<double> params;
  if ( auto items = json.getOptional<rapidjson::Value::ConstArray>("parameters") ) {
    params = parse_number_array(*items, "Formula parameters");
  }

  ast_ = std::make_unique<FormulaAst>(FormulaAst::parse(type_, expression_, params, variableIdx, !generic));
}

Formula::Ref Formula::from_string(const char * data, std::vector<Variable>& inputs) {
  return std::make_shared<Formula>(parse_json_object(data, "Formula"), inputs);
}

double Formula::evaluate(const std::vector<Variable::Type>& values) const {
  if ( generic_ ) {
    throw std::runtime_error("Generic formulas must be evaluated with parameters");
  }
  return ast_->evaluate(values, {});
}

double Formula::evaluate(const std::vector<Variable::Type>& values, const std::vector<double>& params) const {
  return ast_->evaluate(values, params);
}

FormulaRef::FormulaRef(const JSONObject& json, const Correction& context) {
  const auto index = json.getRequired<unsigned>("index");
  try {
    formula_ = context.formula_ref(index);
  } catch (const std::out_of_range&) {
    throw std::runtime_error("FormulaRef index " + std::to_string(index)
        + " is out of range of the Correction generic_formulas list");
  }
  parameters_ = parse_number_array(json.getRequired<rapidjson::Value::ConstArray>("parameters"), "FormulaRef parameters");
}

double FormulaRef::evaluate(const std::vector<Variable::Type>& values) const {
  return formula_->evaluate(values, parameters_);
}

Transform::Transform(const JSONObject& json, const Correction& context) {
  variableIdx_ = detail::find_input_index(json.getRequired<std::string_view>("input"), context.inputs());
  const auto& variable = context.inputs()[variableIdx_];
  if ( variable.type() == Variable::VarType::string ) {
    throw std::runtime_error("Transform cannot rewrite string inputs");
  }
  rule_ = std::make_unique<Content>(resolve_content(json.getRequiredValue("rule"), context));
  content_ = std::make_unique<Content>(resolve_content(json.getRequiredValue("content"), context));
}

double Transform::evaluate(const std::vector<Variable::Type>& values) const {
  TransformScratch scratch(values);
  auto& new_values = scratch.values();

  double vnew = std::visit(node_evaluate{values}, *rule_);
  auto& v = new_values[variableIdx_];
  if ( std::holds_alternative<double>(v) ) {
    v = vnew;
  }
  else if ( std::holds_alternative<int64_t>(v) ) {
    v = (int64_t) std::round(vnew);
  }
  else {
    throw std::logic_error("I should not have ever seen a string");
  }
  return std::visit(node_evaluate{new_values}, *content_);
}

HashPRNG::HashPRNG(const JSONObject& json, const Correction& context)
{
  const auto& inputs = json.getRequired<rapidjson::Value::ConstArray>("inputs");
  variablesIdx_.reserve(inputs.Size());
  for (const auto& input : inputs) {
    if ( ! input.IsString() ) { throw std::runtime_error("invalid hashprng input type"); }
    size_t idx = detail::find_input_index(input.GetString(), context.inputs());
    if ( context.inputs().at(idx).type() == Variable::VarType::string ) {
      throw std::runtime_error("HashPRNG cannot use string inputs as entropy sources");
    }
    variablesIdx_.push_back(idx);
  }
  auto dist = json.getRequired<std::string_view>("distribution");
  if (dist == "stdflat") { dist_ = Distribution::stdflat; }
  else if (dist == "stdnormal") { dist_ = Distribution::stdnormal; }
  else if (dist == "normal") { dist_ = Distribution::normal; }
  else { throw std::runtime_error("invalid distribution type for hashprng"); }

}

double HashPRNG::evaluate(const std::vector<Variable::Type>& values) const {
  pcg32_oneseq gen;
  size_t nbytes = sizeof(uint64_t)*variablesIdx_.size();
  uint64_t* seedData = (uint64_t*) alloca(nbytes);
  for(size_t i=0; i<variablesIdx_.size(); ++i) {
    if ( auto v = std::get_if<int64_t>(&values[variablesIdx_[i]]) ) {
      seedData[i] = static_cast<uint64_t>(*v);
    }
    else if ( auto v = std::get_if<double>(&values[variablesIdx_[i]]) ) {
      static_assert(sizeof(double) == sizeof(uint64_t));
      std::memcpy(&seedData[i], v, sizeof(uint64_t));
    }
    else { throw std::logic_error("I should not have ever seen a string"); }
  }
  gen.seed(XXH64((const void*) seedData, nbytes, 0ul));
  switch (dist_) {
    case Distribution::stdflat:
      return std::uniform_real_distribution<>()(gen);
    case Distribution::stdnormal:
      // if not a temporary, it may reuse the spare value
      return std::normal_distribution<>()(gen);
    case Distribution::normal:
      double u, v, s;
      do {
        // cheap but wrong-ish https://www.pcg-random.org/using-pcg-c.html#generating-doubles
        u = std::ldexp(gen(), -31) - 1;
        v = std::ldexp(gen(), -31) - 1;
        s = u*u + v*v;
      } while ( s>= 1.0 || s == 0.0 );
      return u * std::sqrt(-2.0 * std::log(s) / s);
    default:
      std::abort(); // never reached if the switch is exhaustive
  };
}

Binning::Binning(const JSONObject& json, const Correction& context)
{
  const auto& content = json.getRequired<rapidjson::Value::ConstArray>("content");

  // set bins_
  const auto &edgesObj = json.getRequiredValue("edges");
  if ( edgesObj.IsArray() ) { // non-uniform binning
    std::vector<double> edges = parse_bin_edges(edgesObj.GetArray());
    if ( edges.size() != content.Size() + 1 ) {
      throw std::runtime_error("Inconsistency in Binning: number of content nodes does not match binning");
    }
    detail::NonUniformBins bins{std::move(edges)};
    bins_ = std::move(bins);
  } else if ( edgesObj.IsObject() ) { // UniformBinning
    const JSONObject uniformBins{edgesObj.GetObject()};
    const auto n = uniformBins.getRequired<uint32_t>("n");
    if ( n == 0 ) {
      throw std::runtime_error("Error when processing Binning with UniformBinning: number of bins is zero");
    }
    if ( n != content.Size() ) {
      throw std::runtime_error("Inconsistency in Binning: number of content nodes does not match binning");
    }
    const auto low = uniformBins.getRequired<double>("low");
    const auto high = uniformBins.getRequired<double>("high");
    bins_ = detail::UniformBins{n, low, high};
  } else {
    throw std::runtime_error ("Error when processing Binning: edges are neither an array nor a UniformBinning object");
  }

  variableIdx_ = detail::find_input_index(json.getRequired<std::string_view>("input"), context.inputs());
  if ( context.inputs().at(variableIdx_).type() == Variable::VarType::string ) {
    throw std::runtime_error("Binning cannot use string inputs as binning variables");
  }
  Content default_value{0.};
  const auto& flowbehavior = json.getRequiredValue("flow");
  flow_ = parse_flow_behavior(flowbehavior);
  if (flow_ == detail::FlowBehavior::value) {
      default_value = resolve_content(flowbehavior, context);
  }

  // set bin contents
  for (size_t i=0; i < content.Size(); ++i)
    contents_.push_back(resolve_content(content[i], context));
  contents_.push_back(std::move(default_value));
}

double Binning::evaluate(const std::vector<Variable::Type>& values) const
{
  std::size_t binIdx = find_bin_idx(values[variableIdx_], bins_, flow_, variableIdx_, "Binning");
  const Content& child = contents_[binIdx];
  return std::visit(node_evaluate{values}, child);
}

MultiBinning::MultiBinning(const JSONObject& json, const Correction& context)
{
  const auto& inputs = json.getRequired<rapidjson::Value::ConstArray>("inputs");

  const auto& edges = json.getRequired<rapidjson::Value::ConstArray>("edges");
  if ( edges.Size() != inputs.Size() ) {
    throw std::runtime_error("Inconsistency in MultiBinning: number of edge dimensions ("
        + std::to_string(edges.Size()) + ") does not match number of inputs (" + std::to_string(inputs.Size()) + ")");
  }
  axes_.reserve(edges.Size());
  size_t idx {0};
  for (const auto& dimension : edges) {
    size_t variableIdx = find_input_index(inputs[idx], context.inputs(), "MultiBinning input name");
    if ( context.inputs().at(variableIdx).type() == Variable::VarType::string ) {
      throw std::runtime_error("MultiBinning cannot use string inputs as binning variables");
    }
    if ( dimension.IsArray() ) { // non-uniform binning
      axes_.push_back({variableIdx, 0, detail::NonUniformBins(parse_bin_edges(dimension.GetArray()))});
    } else if ( dimension.IsObject() ) { // UniformBinning
      const JSONObject uniformBins{dimension.GetObject()};
      const auto n = uniformBins.getRequired<uint32_t>("n");
      if ( n == 0 ) {
        auto msg = "Error when processing MultiBinning: number of bins for dimension " + std::to_string(idx) + " is zero";
        throw std::runtime_error(std::move(msg));
      }
      const auto low = uniformBins.getRequired<double>("low");
      const auto high = uniformBins.getRequired<double>("high");
      axes_.push_back({variableIdx, 0, detail::UniformBins{n, low, high}});
    } else {
      auto msg = "Error when processing MultiBinning: edges for dimension " + std::to_string(idx) + " are neither an array nor a UniformBinning object";
      throw std::runtime_error (std::move(msg));
    }
    ++idx;
  }

  const auto& content = json.getRequired<rapidjson::Value::ConstArray>("content");
  size_t stride {1};
  for (size_t dim = axes_.size(); dim-- > 0; ) { // C-ordered: last dimension has unit stride
    axes_[dim].stride = stride;
    stride *= nbins(dim);
  }
  content_.reserve(content.Size() + 1); // + 1 for default value
  for (const auto& item : content) {
    content_.push_back(resolve_content(item, context));
  }
  if ( content_.size() != stride ) {
    throw std::runtime_error("Inconsistency in MultiBinning: number of content nodes does not match binning");
  }

  const auto& flowbehavior = json.getRequiredValue("flow");
  flow_ = parse_flow_behavior(flowbehavior);
  if (flow_ == detail::FlowBehavior::value) {
      content_.push_back(resolve_content(flowbehavior, context));
  }
}

double MultiBinning::evaluate(const std::vector<Variable::Type>& values) const
{
  size_t idx {0};
  size_t localidx {0};
  size_t dim {0};

  for (const auto& [variableIdx, stride, edgesVariant] : axes_) {
    localidx = find_bin_idx(values[variableIdx], edgesVariant, flow_, variableIdx, "MultiBinning");
    if ( localidx == nbins(dim) ) // find_bin_idx is indicating we need to return the default value
      return std::visit(node_evaluate{values}, content_.back());
    idx += localidx * stride;
    ++dim;
  }

  const Content& child = content_.at(idx);
  return std::visit(node_evaluate{values}, child);
}

size_t MultiBinning::nbins(size_t dimension) const
{
  if ( const auto *bins = std::get_if<detail::UniformBins>(&axes_[dimension].bins) )
    return bins->n; // using uniform bins

  // otherwise we must have non-uniform bins
  const auto &bins = std::get<detail::NonUniformBins>(axes_[dimension].bins);
  return bins.size() - 1;
}

Category::Category(const JSONObject& json, const Correction& context)
{
  variableIdx_ = detail::find_input_index(json.getRequired<std::string_view>("input"), context.inputs());
  const auto& variable = context.inputs()[variableIdx_];
  if ( variable.type() == Variable::VarType::string ) {
    map_ = StrMap();
  } // (default-constructed as IntMap)
  for (const auto& kv_pair : json.getRequired<rapidjson::Value::ConstArray>("content"))
  {
    if ( ! (kv_pair.IsObject() && kv_pair.HasMember("key") && kv_pair.HasMember("value")) ) {
      throw std::runtime_error("Expected CategoryItem object");
    }
    if ( kv_pair["key"].IsString() ) {
      if ( variable.type() != Variable::VarType::string ) {
        throw std::runtime_error("Category got a key of type string, but its input is type " + variable.typeStr());
      }
      std::get<StrMap>(map_).try_emplace(kv_pair["key"].GetString(), resolve_content(kv_pair["value"], context));
    }
    else if ( kv_pair["key"].IsInt64() ) {
      if ( variable.type() != Variable::VarType::integer ) {
        throw std::runtime_error("Category got a key of type int, but its input is type " + variable.typeStr());
      }
      std::get<IntMap>(map_).try_emplace(kv_pair["key"].GetInt64(), resolve_content(kv_pair["value"], context));
    }
    else {
      throw std::runtime_error("Invalid key type in Category");
    }
  }

  const auto def = json.FindMember("default");
  if ( def != json.MemberEnd() && ! def->value.IsNull() ) {
    default_ = std::make_unique<Content>(resolve_content(def->value, context));
  }
}

double Category::evaluate(const std::vector<Variable::Type>& values) const {
  const Content* child = nullptr;
  if ( auto pval = std::get_if<std::string>(&values[variableIdx_]) ) {
    const auto& m = std::get<StrMap>(map_);
    auto it = m.find(*pval);
    if ( it != m.end() ) {
      child = &it->second;
    } else if ( default_ ) {
      child = default_.get();
    } else {
      throw std::out_of_range("Index not available in Category for input argument " + std::to_string(variableIdx_) + " val: " + *pval);
    }
  }
  else if ( auto pval = std::get_if<int64_t>(&values[variableIdx_]) ) {
    const auto& m = std::get<IntMap>(map_);
    auto it = m.find(*pval);
    if ( it != m.end() ) {
      child = &it->second;
    } else if ( default_ ) {
      child = default_.get();
    } else {
      throw std::out_of_range("Index not available in Category for input argument " + std::to_string(variableIdx_) + " val: " + std::to_string(*pval));
    }
  } else {
    throw std::runtime_error("Invalid variable type");
  }

  return std::visit(node_evaluate{values}, *child);
}

Correction::Correction(const JSONObject& json) :
  name_(json.getRequired<const char *>("name")),
  description_(json.getOptional<const char*>("description").value_or("")),
  version_(json.getRequired<int>("version")),
  output_(json.getRequired<rapidjson::Value::ConstObject>("output"))
{
  if ( output_.type() != Variable::VarType::real ) { throw std::runtime_error("Outputs can only be real-valued"); }
  for (const auto& item : json.getRequired<rapidjson::Value::ConstArray>("inputs")) {
    if ( ! item.IsObject() ) { throw std::runtime_error("invalid input item type"); }
    inputs_.emplace_back(item.GetObject());
  }
  if ( const auto& items = json.getOptional<rapidjson::Value::ConstArray>("generic_formulas") ) {
    for (const auto& item : *items) {
      if ( ! item.IsObject() ) { throw std::runtime_error("invalid generic_formulas item type"); }
      formula_refs_.push_back(std::make_shared<Formula>(item.GetObject(), *this, true));
    }
  }

  data_ = resolve_content(json.getRequiredValue("data"), *this);
}

double Correction::evaluate(const std::vector<Variable::Type>& values) const {
  if ( values.size() != inputs_.size() ) {
    throw std::invalid_argument("Incorrect number of inputs (got " + std::to_string(values.size())
          + ", expected " + std::to_string(inputs_.size()) + ")");
  }
  for (size_t i=0; i < inputs_.size(); ++i) {
    inputs_[i].validate(values[i]);
  }
  return evaluate_unchecked(values);
}

double Correction::evaluate_unchecked(const std::vector<Variable::Type>& values) const {
  return std::visit(node_evaluate{values}, data_);
}

CompoundCorrection::CompoundCorrection(const JSONObject& json, const CorrectionSet& context) :
  name_(json.getRequired<const char *>("name")),
  description_(json.getOptional<const char*>("description").value_or("")),
  output_(json.getRequired<rapidjson::Value::ConstObject>("output"))
{
  if ( output_.type() != Variable::VarType::real ) { throw std::runtime_error("Outputs can only be real-valued"); }
  for (const auto& item : json.getRequired<rapidjson::Value::ConstArray>("inputs")) {
    if ( ! item.IsObject() ) { throw std::runtime_error("invalid inputs item type"); }
    inputs_.emplace_back(item.GetObject());
  }
  for (const auto& item : json.getRequired<rapidjson::Value::ConstArray>("inputs_update")) {
    if ( ! item.IsString() ) { throw std::runtime_error("invalid inputs_update item type"); }
    size_t idx = input_index(item.GetString());
    if ( inputs_[idx].type() != Variable::VarType::real ) {
      throw std::runtime_error("CompoundCorrection updatable inputs must be real-valued");
    }
    inputs_update_.emplace_back(idx);
  }

  const auto& op = json.getRequired<std::string_view>("input_op");
  if ( op == "+" ) { input_op_ = UpdateOp::Add; }
  else if ( op == "*" ) { input_op_ = UpdateOp::Multiply; }
  else if ( op == "/" ) { input_op_ = UpdateOp::Divide; }
  else { throw std::runtime_error("Invalid CompoundCorrection input update op"); }

  const auto& out_op = json.getRequired<std::string_view>("output_op");
  if ( out_op == "+" ) { output_op_ = UpdateOp::Add; }
  else if ( out_op == "*" ) { output_op_ = UpdateOp::Multiply; }
  else if ( out_op == "/" ) { output_op_ = UpdateOp::Divide; }
  else if ( out_op == "last" ) { output_op_ = UpdateOp::Last; }
  else { throw std::runtime_error("Invalid CompoundCorrection output update op"); }

  for (const auto& item : json.getRequired<rapidjson::Value::ConstArray>("stack")) {
    if ( ! item.IsString() ) { throw std::runtime_error("Invalid type"); }
    Correction::Ref corr;
    try {
      corr = context.at(item.GetString());
    } catch (std::out_of_range& ex) {
      throw std::runtime_error("CompoundCorrection constituent "
          + std::string(item.GetString()) + " not found in the CorrectionSet");
    }
    std::vector<size_t> inmap;
    for (const auto& input : corr->inputs()) {
      inmap.push_back(input_index(input.name()));
    }
    stack_.emplace_back(std::move(inmap), corr);
  }
}

size_t CompoundCorrection::input_index(const std::string_view name) const {
  return detail::find_input_index(name, inputs_);
}

double CompoundCorrection::evaluate(const std::vector<Variable::Type>& values) const {
  if ( values.size() != inputs_.size() ) {
    throw std::invalid_argument("Incorrect number of inputs (got " + std::to_string(values.size())
          + ", expected " + std::to_string(inputs_.size()) + ")");
  }
  for (size_t i=0; i < inputs_.size(); ++i) {
    inputs_[i].validate(values[i]);
  }
  return evaluate_unchecked(values);
}

double CompoundCorrection::evaluate_unchecked(const std::vector<Variable::Type>& values) const {
  // Per-thread scratch storage. This call site is not re-entrant so we
  // can use a simpler implementation than for TransformScratch
  static thread_local std::vector<Variable::Type> ivalues;
  static thread_local std::vector<Variable::Type> cvalues;

  ivalues = values;
  cvalues.reserve(values.size());

  double out = 0.;
  double sf = 0.;
  bool start{true};
  for(const auto& [inmap, corr] : stack_) {
    cvalues.clear();
    for(size_t pos : inmap) cvalues.push_back(ivalues[pos]);
    sf = corr->evaluate(cvalues);
    for(size_t pos : inputs_update_) {
      switch ( input_op_ ) {
        case UpdateOp::Add: std::get<double>(ivalues[pos]) += sf; break;
        case UpdateOp::Multiply: std::get<double>(ivalues[pos]) *= sf; break;
        case UpdateOp::Divide: std::get<double>(ivalues[pos]) /= sf; break;
        case UpdateOp::Last: throw std::logic_error("Illegal update op");
      }
    }
    if ( start ) { out = sf; start = false; }
    else {
      switch ( output_op_ ) {
        case UpdateOp::Add: out += sf; break;
        case UpdateOp::Multiply: out *= sf; break;
        case UpdateOp::Divide: out /= sf; break;
        case UpdateOp::Last: out = sf;
      }
    }
  }
  return out;
}

std::unique_ptr<CorrectionSet> CorrectionSet::from_file(const std::string& fn) {
  rapidjson::Document json;
  FILE* fp = fopen(fn.c_str(), "rb");
  if ( fp == nullptr ) {
    throw std::runtime_error("Failed to open file: " + fn);
  }
  constexpr unsigned char magicref[2] = {0x1f, 0x8b};
  unsigned char magic[2];
  if (fread(magic, sizeof *magic, 2, fp) != 2) {
    fclose(fp);
    throw std::runtime_error("Failed to read file magic: " + fn);
  }
  rewind(fp);
  char readBuffer[65536];
  rapidjson::ParseResult ok;
  if (memcmp(magic, magicref, sizeof(magic)) == 0) {
    fclose(fp);
#ifdef WITH_ZLIB
    gzFile_s* fpz = gzopen(fn.c_str(), "r");
    if ( fpz == nullptr ) {
      throw std::runtime_error("Failed to open gzip-compressed file: " + fn);
    }
    rapidjson::GzFileReadStream is(fpz, readBuffer, sizeof(readBuffer));
    ok = json.ParseStream<rapidjson::kParseNanAndInfFlag>(is);
    gzclose(fpz);
#else
    throw std::runtime_error("Gzip-compressed JSON files are only supported if ZLIB is found when the package is built");
#endif
  } else {
    rapidjson::FileReadStream is(fp, readBuffer, sizeof(readBuffer));
    ok = json.ParseStream<rapidjson::kParseNanAndInfFlag>(is);
    fclose(fp);
  }
  if (!ok) { throw_parse_error(ok); }
  if ( ! json.IsObject() ) { throw std::runtime_error("Expected CorrectionSet object"); }
  return std::make_unique<CorrectionSet>(json);
}

std::unique_ptr<CorrectionSet> CorrectionSet::from_string(const char * data) {
  return std::make_unique<CorrectionSet>(parse_json_object(data, "CorrectionSet"));
}

CorrectionSet::CorrectionSet(const JSONObject& json) {
  schema_version_ = json.getRequired<int>("schema_version");
  if ( schema_version_ > evaluator_version ) {
    throw std::runtime_error("Evaluator is designed for schema v" + std::to_string(evaluator_version) + " and is not forward-compatible");
  }
  else if ( schema_version_ < evaluator_version ) {
    throw std::runtime_error("Evaluator is designed for schema v" + std::to_string(evaluator_version) + " and is not backward-compatible");
  }
  description_ = json.getOptional<const char*>("description").value_or("");
  for (const auto& item : json.getRequired<rapidjson::Value::ConstArray>("corrections")) {
    if ( ! item.IsObject() ) { throw std::runtime_error("Expected Correction object"); }
    auto corr = std::make_shared<Correction>(item.GetObject());
    if ( corrections_.find(corr->name()) != corrections_.end() ) {
      throw std::runtime_error("Duplicate Correction name: " + corr->name());
    }
    corrections_[corr->name()] = corr;
  }
  if (auto items = json.getOptional<rapidjson::Value::ConstArray>("compound_corrections")) {
    for (const auto& item : *items) {
      if ( ! item.IsObject() ) { throw std::runtime_error("Expected CompoundCorrection object"); }
      auto corr = std::make_shared<CompoundCorrection>(item.GetObject(), *this);
      if ( compoundcorrections_.find(corr->name()) != compoundcorrections_.end() ) {
        throw std::runtime_error("Duplicate CompoundCorrection name: " + corr->name());
      }
      compoundcorrections_[corr->name()] = corr;
    }
  }
}

bool CorrectionSet::validate() {
  // TODO: validate with https://rapidjson.org/md_doc_schema.html
  return true;
}
