#include "opcua_client.h"

#include <open62541pp/open62541pp.hpp>

#include <boost/json.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_set>
#include <vector>

#include "certificates.h"

namespace {

std::string ToString(std::string_view value) {
  return std::string(value);
}

std::string ToString(const opcua::String& value) {
  return ToString(static_cast<std::string_view>(value));
}

std::string StatusToString(opcua::StatusCode status_code) {
  char buffer[32];
  std::snprintf(buffer, sizeof(buffer), "0x%08X", status_code.get());
  std::string name = ToString(status_code.name());
  if (name == "Unknown StatusCode") {
    // Codes outside open62541's table (e.g. vendor-specific server codes):
    // classify by the severity bits, OPC UA Part 4 §7.38,
    // https://reference.opcfoundation.org/Core/Part4/v105/docs/7.38
    name = status_code.isBad()         ? "Bad (vendor-specific)"
           : status_code.isUncertain() ? "Uncertain (vendor-specific)"
                                       : "Good (vendor-specific)";
  }
  return name + " (" + buffer + ")";
}

std::string NodeClassName(opcua::NodeClass node_class) {
  switch (node_class) {
    case opcua::NodeClass::Object:
      return "Object";
    case opcua::NodeClass::Variable:
      return "Variable";
    case opcua::NodeClass::Method:
      return "Method";
    case opcua::NodeClass::ObjectType:
      return "ObjectType";
    case opcua::NodeClass::VariableType:
      return "VariableType";
    case opcua::NodeClass::ReferenceType:
      return "ReferenceType";
    case opcua::NodeClass::DataType:
      return "DataType";
    case opcua::NodeClass::View:
      return "View";
    default:
      return "Unspecified";
  }
}

std::string SecurityModeName(opcua::MessageSecurityMode mode) {
  switch (mode) {
    case opcua::MessageSecurityMode::None:
      return "None";
    case opcua::MessageSecurityMode::Sign:
      return "Sign";
    case opcua::MessageSecurityMode::SignAndEncrypt:
      return "SignAndEncrypt";
    default:
      return "Invalid";
  }
}

std::string UserTokenName(opcua::UserTokenType type) {
  switch (type) {
    case opcua::UserTokenType::Anonymous:
      return "Anonymous";
    case opcua::UserTokenType::Username:
      return "UserName";
    case opcua::UserTokenType::Certificate:
      return "Certificate";
    case opcua::UserTokenType::IssuedToken:
      return "IssuedToken";
    default:
      return "Unknown";
  }
}

opcua::MessageSecurityMode ParseSecurityMode(const std::string& mode) {
  if (mode == "None") {
    return opcua::MessageSecurityMode::None;
  }
  if (mode == "Sign") {
    return opcua::MessageSecurityMode::Sign;
  }
  if (mode == "SignAndEncrypt") {
    return opcua::MessageSecurityMode::SignAndEncrypt;
  }
  throw std::runtime_error("Unsupported security mode: " + mode);
}

constexpr std::string_view kSecurityPolicyPrefix =
    "http://opcfoundation.org/UA/SecurityPolicy#";
// The policies that protect a connection, by their short names.
constexpr std::string_view kSecurityPolicies[] = {
    "Basic256Sha256", "Aes128_Sha256_RsaOaep", "Aes256_Sha256_RsaPss"};

std::string SecurityPolicyUri(std::string_view name) {
  return ToString(kSecurityPolicyPrefix) + ToString(name);
}

// Resolves --security-policy to its URI: a short name such as Basic256Sha256,
// or the full URI. An unknown name is an error, because passing it on would
// only come back as "no suitable endpoint".
std::string ResolveSecurityPolicyUri(const std::string& policy) {
  std::string known = "None";
  if (policy == known || policy == SecurityPolicyUri(known)) {
    return SecurityPolicyUri(known);
  }
  for (const auto name : kSecurityPolicies) {
    if (policy == name || policy == SecurityPolicyUri(name)) {
      return SecurityPolicyUri(name);
    }
    known += ", " + ToString(name);
  }
  throw std::runtime_error("Unsupported security policy: " + policy +
                           " (supported: " + known + ")");
}

// What the security options ask for, with the gaps filled in.
struct SecuritySelection {
  opcua::MessageSecurityMode mode = opcua::MessageSecurityMode::None;
  // Empty leaves the choice to the library, which takes the endpoint the
  // server itself rates highest (securityLevel, OPC UA Part 4 §7.14).
  std::string policy_uri;
};

// Works out the channel security and rejects combinations in which an option
// would change nothing. They used to be accepted in silence, so a user who
// passed a policy believed the connection was protected when it was not.
SecuritySelection SelectSecurity(const SecurityOptions& options) {
  const bool has_certificate = !options.cert.empty() || !options.key.empty();
  if (options.cert.empty() != options.key.empty()) {
    throw std::runtime_error("--cert and --key must be given together");
  }
  if (!options.password.empty() && options.username.empty()) {
    throw std::runtime_error("--password has no effect without --username");
  }

  SecuritySelection selection;
  if (!options.policy.empty()) {
    selection.policy_uri = ResolveSecurityPolicyUri(options.policy);
  }
  const bool policy_is_none =
      selection.policy_uri == ResolveSecurityPolicyUri("None");

  if (!options.mode.empty()) {
    selection.mode = ParseSecurityMode(options.mode);
  } else if (policy_is_none) {
    selection.mode = opcua::MessageSecurityMode::None;
  } else if (!options.policy.empty() || has_certificate) {
    selection.mode = opcua::MessageSecurityMode::SignAndEncrypt;
  }

  if (selection.mode == opcua::MessageSecurityMode::None) {
    if (!options.policy.empty() && !policy_is_none) {
      throw std::runtime_error("--security-policy=" + options.policy +
                               " needs --security-mode=Sign or SignAndEncrypt");
    }
    if (!options.ca.empty()) {
      throw std::runtime_error(
          "--ca has no effect on an unsecured connection; add "
          "--security-mode=SignAndEncrypt with --cert and --key");
    }
    // With a user name the certificate still does something: it lets the client
    // encrypt the password (OPC UA Part 4 §7.40.2).
    if (has_certificate && options.username.empty()) {
      throw std::runtime_error(
          "--cert and --key have no effect on an unsecured connection without "
          "--username");
    }
    return selection;
  }

  if (policy_is_none) {
    throw std::runtime_error("--security-mode=" + options.mode +
                             " needs a --security-policy other than None");
  }
  if (!has_certificate) {
    throw std::runtime_error(
        "A secured connection needs a client certificate: pass --cert and "
        "--key");
  }
  return selection;
}

bool HasSecurityPolicy(const UA_ClientConfig& config, const std::string& uri) {
  for (std::size_t i = 0; i < config.securityPoliciesSize; ++i) {
    const UA_String& known = config.securityPolicies[i].policyUri;
    if (uri == std::string_view(reinterpret_cast<const char*>(known.data),
                                known.length)) {
      return true;
    }
  }
  return false;
}

opcua::NodeId ParseNodeId(const std::string& text) {
  unsigned int ns = 0;
  std::string rest = text;
  if (rest.rfind("ns=", 0) == 0) {
    const auto semi = rest.find(';');
    if (semi == std::string::npos) {
      throw std::runtime_error("Invalid NodeId: missing ';' after namespace");
    }
    ns = static_cast<unsigned int>(std::stoul(rest.substr(3, semi - 3)));
    rest = rest.substr(semi + 1);
  }
  if (rest.rfind("i=", 0) == 0) {
    return opcua::NodeId(static_cast<opcua::NamespaceIndex>(ns),
                         static_cast<uint32_t>(std::stoul(rest.substr(2))));
  }
  if (rest.rfind("s=", 0) == 0) {
    return opcua::NodeId(static_cast<opcua::NamespaceIndex>(ns),
                         rest.substr(2));
  }
  throw std::runtime_error("Unsupported NodeId format: " + text +
                           " (supported: i=, ns=N;i=, ns=N;s=)");
}

// Canonical OPC UA NodeId text without the surrounding quotes that
// opcua::toString adds — the form UANodeSet uses for NodeId attributes and
// references, and the form every command emits: i=2253, ns=7;i=310,
// ns=1;s=the.node. Quoted output could not be pasted back into another
// invocation, and in --json it forced consumers to strip the inner quotes.
std::string FormatNodeId(const opcua::NodeId& id) {
  std::string out;
  if (id.namespaceIndex() != 0) {
    out += "ns=" + std::to_string(id.namespaceIndex()) + ";";
  }
  switch (id.identifierType()) {
    case opcua::NodeIdType::Numeric:
      out += "i=" + std::to_string(*id.identifierIf<uint32_t>());
      break;
    case opcua::NodeIdType::String:
      out += "s=" + ToString(*id.identifierIf<opcua::String>());
      break;
    case opcua::NodeIdType::Guid:
    case opcua::NodeIdType::ByteString:
      // Rare in a SCADA address space; fall back to the library rendering
      // with its quotes stripped.
      out = ToString(opcua::toString(id));
      if (out.size() >= 2 && out.front() == '"' && out.back() == '"') {
        out = out.substr(1, out.size() - 2);
      }
      break;
  }
  return out;
}

opcua::AttributeId AttributeId(const std::string& name) {
  if (name == "Value")
    return opcua::AttributeId::Value;
  if (name == "DisplayName")
    return opcua::AttributeId::DisplayName;
  if (name == "BrowseName")
    return opcua::AttributeId::BrowseName;
  if (name == "DataType")
    return opcua::AttributeId::DataType;
  if (name == "NodeClass")
    return opcua::AttributeId::NodeClass;
  if (name == "Description")
    return opcua::AttributeId::Description;
  if (name == "AccessLevel")
    return opcua::AttributeId::AccessLevel;
  // The caller-specific narrowing of AccessLevel (OPC UA Part 3 §5.6.2). Worth
  // having beside AccessLevel: the difference between the two is exactly what
  // this session may not do, which is otherwise only visible by trying it.
  if (name == "UserAccessLevel")
    return opcua::AttributeId::UserAccessLevel;
  if (name == "Executable")
    return opcua::AttributeId::Executable;
  if (name == "UserExecutable")
    return opcua::AttributeId::UserExecutable;
  // What each Role is granted on this node, and the subset the caller's own
  // Roles give it (OPC UA Part 3 §5.2.9/§5.2.10). Reading RolePermissions off a
  // node carrying no per-node override is how you see a server's DEFAULT
  // role -> permission map -- the spec models grants per node and per
  // namespace, never on RoleType, so there is no other place to ask.
  if (name == "RolePermissions")
    return opcua::AttributeId::RolePermissions;
  if (name == "UserRolePermissions")
    return opcua::AttributeId::UserRolePermissions;
  if (name == "EventNotifier")
    return opcua::AttributeId::EventNotifier;
  if (name == "NodeId")
    return opcua::AttributeId::NodeId;
  throw std::runtime_error("Unsupported attribute: " + name);
}

std::string VariantTypeName(const opcua::Variant& variant) {
  if (variant.type() == nullptr) {
    return "Null";
  }
  return variant.type()->typeName;
}

// Calls `visit` with element `index` of the variant, statically typed as the
// variant's data type. Scalars are treated as a single element at index 0, so
// scalar and array values share one rendering path. Returns false when the
// data type is not one rendered natively (structures, ExtensionObjects, ...),
// leaving it to the caller to fall back to the type name.
template <typename Visitor>
bool VisitVariantElement(const opcua::Variant& variant,
                         std::size_t index,
                         Visitor&& visit) {
  const auto dispatch = [&]<typename T>() {
    if (!variant.isType<T>()) {
      return false;
    }
    visit(variant.isScalar() ? variant.scalar<T>() : variant.array<T>()[index]);
    return true;
  };
  return dispatch.template operator()<bool>() ||
         dispatch.template operator()<UA_SByte>() ||
         dispatch.template operator()<UA_Byte>() ||
         dispatch.template operator()<UA_Int16>() ||
         dispatch.template operator()<UA_UInt16>() ||
         dispatch.template operator()<UA_Int32>() ||
         dispatch.template operator()<UA_UInt32>() ||
         dispatch.template operator()<UA_Int64>() ||
         dispatch.template operator()<UA_UInt64>() ||
         dispatch.template operator()<UA_Float>() ||
         dispatch.template operator()<UA_Double>() ||
         dispatch.template operator()<opcua::String>() ||
         dispatch.template operator()<opcua::ByteString>() ||
         dispatch.template operator()<opcua::LocalizedText>() ||
         dispatch.template operator()<opcua::QualifiedName>() ||
         dispatch.template operator()<opcua::NodeId>() ||
         dispatch.template operator()<opcua::DateTime>() ||
         dispatch.template operator()<opcua::StatusCode>() ||
         // A structure rather than a builtin, listed here because the
         // RolePermissions / UserRolePermissions attributes carry nothing else
         // and rendering them as "<RolePermissionType>" would make those
         // attributes readable but not legible.
         dispatch.template operator()<UA_RolePermissionType>();
}

// The PermissionType bits set in `permissions`, joined with '|'
// (OPC UA Part 3 §8.55). Named rather than numeric: the point of reading a
// RolePermissions attribute is to see what a Role may do, and 69729 does not
// say that.
// https://reference.opcfoundation.org/Core/Part3/v105/docs/8.55
std::string PermissionBitsToString(UA_UInt32 permissions) {
  static constexpr std::pair<UA_UInt32, std::string_view> kBits[] = {
      {UA_PERMISSIONTYPE_BROWSE, "Browse"},
      {UA_PERMISSIONTYPE_READROLEPERMISSIONS, "ReadRolePermissions"},
      {UA_PERMISSIONTYPE_WRITEATTRIBUTE, "WriteAttribute"},
      {UA_PERMISSIONTYPE_WRITEROLEPERMISSIONS, "WriteRolePermissions"},
      {UA_PERMISSIONTYPE_WRITEHISTORIZING, "WriteHistorizing"},
      {UA_PERMISSIONTYPE_READ, "Read"},
      {UA_PERMISSIONTYPE_WRITE, "Write"},
      {UA_PERMISSIONTYPE_READHISTORY, "ReadHistory"},
      {UA_PERMISSIONTYPE_INSERTHISTORY, "InsertHistory"},
      {UA_PERMISSIONTYPE_MODIFYHISTORY, "ModifyHistory"},
      {UA_PERMISSIONTYPE_DELETEHISTORY, "DeleteHistory"},
      {UA_PERMISSIONTYPE_RECEIVEEVENTS, "ReceiveEvents"},
      {UA_PERMISSIONTYPE_CALL, "Call"},
      {UA_PERMISSIONTYPE_ADDREFERENCE, "AddReference"},
      {UA_PERMISSIONTYPE_REMOVEREFERENCE, "RemoveReference"},
      {UA_PERMISSIONTYPE_DELETENODE, "DeleteNode"},
      {UA_PERMISSIONTYPE_ADDNODE, "AddNode"},
  };

  std::string out;
  UA_UInt32 recognised = 0;
  for (const auto& [bit, name] : kBits) {
    if ((permissions & bit) != 0) {
      if (!out.empty()) {
        out += '|';
      }
      out += name;
      recognised |= bit;
    }
  }
  // Anything outside the seventeen defined bits is reported rather than
  // dropped: a server setting one is saying something this build does not
  // understand, and silently showing the bits it does recognise would misstate
  // the grant as smaller than it is.
  if (const UA_UInt32 unknown = permissions & ~recognised; unknown != 0) {
    if (!out.empty()) {
      out += '|';
    }
    out += "0x" + std::format("{:x}", unknown);
  }
  return out.empty() ? "None" : out;
}

std::string DateTimeToString(opcua::DateTime value);

// A ByteString is opaque bytes, not text, so it is rendered as lowercase hex:
// the value can then be compared and pasted. Two renderings are deliberately
// *visible* rather than empty. A zero-length ByteString reads "<empty>",
// because the ByteString this tool most often shows is an EventId, which OPC
// UA Part 5 §6.4.2 makes mandatory on every event — an event carrying no
// EventId is a server defect, and rendering it as nothing at all would hide
// exactly the thing worth seeing. Long blobs (a certificate, say) are cut at
// 64 bytes with the true length appended rather than flooding a line.
std::string ByteStringToString(const opcua::ByteString& value) {
  if (value.empty()) {
    return "<empty>";
  }
  static constexpr char kHexDigits[] = "0123456789abcdef";
  constexpr std::size_t kMaxBytes = 64;
  const std::size_t shown = std::min(value.size(), kMaxBytes);
  std::string out;
  out.reserve(shown * 2 + 24);
  for (std::size_t i = 0; i < shown; ++i) {
    const auto byte = static_cast<unsigned char>(value.data()[i]);
    out += kHexDigits[byte >> 4U];
    out += kHexDigits[byte & 0x0FU];
  }
  if (shown < value.size()) {
    out += "…(" + std::to_string(value.size()) + " bytes)";
  }
  return out;
}

// Shortest round-trip rendering. std::to_string would print a Double with six
// fixed decimals, which silently turns a 1e-9 measurement into "0.000000" —
// unacceptable in a tool whose whole job is reporting what a server holds.
template <typename T>
std::string FloatToString(T value) {
  char buffer[64];
  const auto [end, error] =
      std::to_chars(buffer, buffer + sizeof(buffer), value);
  if (error != std::errc()) {
    return std::to_string(value);
  }
  return std::string(buffer, end);
}

std::string ElementToString(const opcua::Variant& variant, std::size_t index) {
  std::string out;
  const bool rendered =
      VisitVariantElement(variant, index, [&out](const auto& element) {
        using T = std::decay_t<decltype(element)>;
        if constexpr (std::is_same_v<T, bool>) {
          out = element ? "true" : "false";
        } else if constexpr (std::is_same_v<T, opcua::String>) {
          out = ToString(element);
        } else if constexpr (std::is_same_v<T, opcua::ByteString>) {
          out = ByteStringToString(element);
        } else if constexpr (std::is_same_v<T, opcua::LocalizedText>) {
          out = ToString(element.text());
        } else if constexpr (std::is_same_v<T, opcua::QualifiedName>) {
          out = ToString(element.name());
        } else if constexpr (std::is_same_v<T, opcua::NodeId>) {
          // Canonical "ns=2;i=1001" text, not the library's quoted form: it
          // can be pasted straight back into another opcua-cli invocation.
          out = FormatNodeId(element);
        } else if constexpr (std::is_same_v<T, opcua::DateTime>) {
          out = DateTimeToString(element);
        } else if constexpr (std::is_same_v<T, opcua::StatusCode>) {
          out = StatusToString(element);
        } else if constexpr (std::is_same_v<T, UA_RolePermissionType>) {
          // "i=15680=Browse|Read|Write|Call" — the Role, then what it may do.
          // The role id keeps the canonical text form so it can be pasted into
          // another invocation to read the Role node itself.
          out = FormatNodeId(opcua::NodeId{element.roleId}) + "=" +
                PermissionBitsToString(element.permissions);
        } else if constexpr (std::is_floating_point_v<T>) {
          out = FloatToString(element);
        } else {
          out = std::to_string(element);
        }
      });
  return rendered ? out : "<" + VariantTypeName(variant) + ">";
}

// Typed JSON for one element. Numbers stay numbers so `jq` arithmetic works;
// everything else becomes the same text `read` shows.
boost::json::value ElementToJson(const opcua::Variant& variant,
                                 std::size_t index) {
  boost::json::value out;
  const bool rendered =
      VisitVariantElement(variant, index, [&](const auto& element) {
        using T = std::decay_t<decltype(element)>;
        if constexpr (std::is_same_v<T, bool>) {
          out = element;
        } else if constexpr (std::is_floating_point_v<T>) {
          // JSON has no NaN/Infinity literal and a device can absolutely
          // report one, so fall back to the text form rather than emit
          // something no JSON parser will accept.
          if (std::isfinite(element)) {
            out = static_cast<double>(element);
          } else {
            out = boost::json::string(std::to_string(element));
          }
        } else if constexpr (std::is_signed_v<T>) {
          out = static_cast<std::int64_t>(element);
        } else if constexpr (std::is_integral_v<T>) {
          out = static_cast<std::uint64_t>(element);
        } else {
          out = boost::json::string(ElementToString(variant, index));
        }
      });
  return rendered ? out : boost::json::value();
}

// A variant with no data type at all carries no value. Anything else is either
// a scalar or an array — and an array of length zero is still an array, not a
// null: "this server serves no namespaces" and "this attribute is unset" are
// different answers and must not render alike.
bool IsNullVariant(const opcua::Variant& variant) {
  return variant.type() == nullptr;
}

// Single-line rendering used by `watch` and by the human `Value:` line.
std::string VariantToString(const opcua::Variant& variant) {
  if (IsNullVariant(variant)) {
    return "null";
  }
  if (variant.isScalar()) {
    return ElementToString(variant, 0);
  }
  std::string out = "[";
  const std::size_t count = variant.arrayLength();
  for (std::size_t i = 0; i < count; ++i) {
    if (i != 0) {
      out += ", ";
    }
    out += ElementToString(variant, i);
  }
  return out + "]";
}

// Per-element rendering for the human `read` output. Only arrays get one; a
// scalar is fully described by VariantToString.
std::optional<std::vector<std::string>> VariantToElements(
    const opcua::Variant& variant) {
  if (IsNullVariant(variant) || variant.isScalar()) {
    return std::nullopt;
  }
  std::vector<std::string> elements;
  elements.reserve(variant.arrayLength());
  for (std::size_t i = 0; i < variant.arrayLength(); ++i) {
    elements.push_back(ElementToString(variant, i));
  }
  return elements;
}

// Typed rendering for --json: a scalar stays a JSON scalar, an array becomes a
// real JSON array (never the string "<array>").
boost::json::value VariantToJson(const opcua::Variant& variant) {
  if (IsNullVariant(variant)) {
    return boost::json::value();
  }
  if (variant.isScalar()) {
    return ElementToJson(variant, 0);
  }
  boost::json::array out;
  out.reserve(variant.arrayLength());
  for (std::size_t i = 0; i < variant.arrayLength(); ++i) {
    out.push_back(ElementToJson(variant, i));
  }
  return out;
}

std::string DateTimeToString(opcua::DateTime value) {
  if (value.get() == 0) {
    return "";
  }
  const UA_DateTimeStruct dts = value.toStruct();
  char buffer[40];
  std::snprintf(buffer, sizeof(buffer), "%04u-%02u-%02uT%02u:%02u:%02uZ",
                dts.year, dts.month, dts.day, dts.hour, dts.min, dts.sec);
  return buffer;
}

opcua::Variant MakeVariant(const std::string& value, const std::string& type) {
  if (type == "Boolean") {
    return opcua::Variant(value == "true" || value == "1");
  }
  if (type == "SByte") {
    return opcua::Variant(static_cast<UA_SByte>(std::stoi(value)));
  }
  if (type == "Byte") {
    return opcua::Variant(static_cast<UA_Byte>(std::stoul(value)));
  }
  if (type == "Int16") {
    return opcua::Variant(static_cast<UA_Int16>(std::stoi(value)));
  }
  if (type == "UInt16") {
    return opcua::Variant(static_cast<UA_UInt16>(std::stoul(value)));
  }
  if (type == "Int32" || type.empty()) {
    return opcua::Variant(static_cast<UA_Int32>(std::stoi(value)));
  }
  if (type == "UInt32") {
    return opcua::Variant(static_cast<UA_UInt32>(std::stoul(value)));
  }
  if (type == "Int64") {
    return opcua::Variant(static_cast<UA_Int64>(std::stoll(value)));
  }
  if (type == "UInt64") {
    return opcua::Variant(static_cast<UA_UInt64>(std::stoull(value)));
  }
  if (type == "Float") {
    return opcua::Variant(static_cast<UA_Float>(std::stof(value)));
  }
  if (type == "Double") {
    return opcua::Variant(static_cast<UA_Double>(std::stod(value)));
  }
  if (type == "String") {
    return opcua::Variant(value);
  }
  throw std::runtime_error("Unsupported write type: " + type);
}

const char* LogLevelName(opcua::LogLevel level) {
  switch (level) {
    case opcua::LogLevel::Trace:
      return "trace";
    case opcua::LogLevel::Debug:
      return "debug";
    case opcua::LogLevel::Info:
      return "info";
    case opcua::LogLevel::Warning:
      return "warn";
    case opcua::LogLevel::Error:
      return "error";
    case opcua::LogLevel::Fatal:
      return "fatal";
  }
  return "log";
}

// Builds the client log function honoring the --debug/--debug-stderr/
// --debug-file options. stdout is reserved for command output (including
// machine-readable --json), so logs never go there unless --debug explicitly
// asks for full logging on stdout; without --debug only warnings and worse
// are shown, on stderr. `file` outlives the returned function (owned by
// OpcuaClient::Impl).
//
// `hide_warnings` is read for every message. It is set while the client loads
// its certificate: open62541 then tries the certificate with every security
// policy it knows and warns about each that wants another kind of key, eight
// lines for an ordinary RSA certificate. Full logging still shows them.
opcua::LogFunction MakeLogFunction(const SecurityOptions& options,
                                   std::FILE* file,
                                   const bool& hide_warnings) {
  std::FILE* destination = file != nullptr        ? file
                           : options.debug_stderr ? stderr
                           : options.debug        ? stdout
                                                  : stderr;
  // Any of the three debug flags turns on full logging, not just --debug.
  // Keying the level off --debug alone made --debug-stderr a complete no-op:
  // it selected the destination logs already went to and left the threshold at
  // Warning, so asking for debug output produced no extra output at all.
  // --debug-file was nearly as bad, writing a file that stayed empty on a
  // healthy run. Nobody passes a debug flag to change nothing.
  const bool full_logging =
      options.debug || options.debug_stderr || !options.debug_file.empty();
  const opcua::LogLevel min_level =
      full_logging ? opcua::LogLevel::Debug : opcua::LogLevel::Warning;
  return [destination, min_level, &hide_warnings](
             opcua::LogLevel level, opcua::LogCategory /*category*/,
             std::string_view message) {
    if (level < min_level) {
      return;
    }
    if (hide_warnings && min_level == opcua::LogLevel::Warning &&
        level == opcua::LogLevel::Warning) {
      return;
    }
    std::fprintf(destination, "[%s] %.*s\n", LogLevelName(level),
                 static_cast<int>(message.size()), message.data());
    std::fflush(destination);
  };
}

// BadAttributeIdInvalid is the server correctly saying "this node has no such
// attribute" — most often `read --attribute=Value` aimed at an Object, which
// is a folder-like node with no value at all. Reported bare it reads like the
// CLI broke, so name the node class and point at what to do instead. Only
// reached on the error path, so the extra read costs nothing in the good case.
std::string ExplainAttributeIdInvalid(opcua::Client& client,
                                      const opcua::NodeId& node_id,
                                      const std::string& attribute) {
  std::string node_class = "This";
  auto read_class = opcua::services::readAttribute(
      client, node_id, opcua::AttributeId::NodeClass,
      opcua::TimestampsToReturn::Neither);
  if (read_class && read_class->hasValue()) {
    node_class = NodeClassName(static_cast<opcua::NodeClass>(
                     read_class->value().scalar<int32_t>())) +
                 " node";
  }
  std::string hint = node_class + " has no " + attribute +
                     " attribute — the server rejected the request, the "
                     "connection is fine.";
  if (attribute == "Value") {
    hint +=
        " Only Variable and VariableType nodes carry a Value; try "
        "--attribute=DisplayName, or browse this node for child variables.";
  }
  return hint;
}

// Rejects transports this client cannot speak, before open62541 answers with a
// bare BadTcpEndpointUrlInvalid that reads like a typo in the URL. See
// docs/transport.md for the full reasoning; the short version is that
// open62541 1.5 ships no WebSocket transport at all, and a server's WebSocket
// endpoint typically carries the UA-JSON mapping rather than the binary
// protocol this client encodes.
void ValidateEndpointScheme(const std::string& endpoint) {
  static constexpr std::string_view kWebSocketSchemes[] = {
      "opc.wss://", "opc.ws://", "wss://", "ws://", "https://", "http://"};
  for (const auto scheme : kWebSocketSchemes) {
    if (endpoint.rfind(scheme, 0) != 0) {
      continue;
    }
    throw std::runtime_error(
        std::string("unsupported endpoint scheme '") + std::string(scheme) +
        "': opcua-cli speaks OPC UA binary over TCP (opc.tcp://) only.\n"
        "  WebSocket endpoints are usually the UA-JSON mapping (subprotocol "
        "opcua+uajson), a different\n"
        "  wire encoding, and open62541 provides no WebSocket transport to "
        "build on either.\n"
        "  Use the server's opc.tcp:// endpoint, tunnelling if it is not "
        "routable: ssh -L 4840:localhost:4840 HOST\n"
        "  then: opcua-cli read opc.tcp://localhost:4840 i=2255");
  }
}

// Browses one node's forward hierarchical references. `status` receives the
// service result so the caller can tell a refusal from a childless node —
// returning a bare empty vector on Bad conflates the two, and a diagnostic
// client that reports "no children" when the server said BadUserAccessDenied
// is misreporting what the server holds.
//
// browseAll rather than browse: it follows continuation points, so a node with
// more references than the server returns in one response is not silently
// truncated (dump:nodeset has always used it for the same reason).
std::vector<BrowseEntry> BrowseNode(opcua::Client& client,
                                    const opcua::NodeId& node_id,
                                    bool recursive,
                                    int depth,
                                    opcua::StatusCode& status) {
  opcua::BrowseDescription description(
      node_id, opcua::BrowseDirection::Forward,
      opcua::ReferenceTypeId::HierarchicalReferences, true,
      opcua::NodeClass::Unspecified, opcua::BrowseResultMask::All);

  auto response = opcua::services::browseAll(client, description);
  status = response.code();
  std::vector<BrowseEntry> entries;
  if (status.isBad()) {
    return entries;
  }

  for (const auto& ref : response.value()) {
    if (!ref.nodeId().isLocal() ||
        ref.nodeId().nodeId().identifierType() == opcua::NodeIdType::Guid) {
      continue;
    }
    BrowseEntry entry;
    entry.name = ToString(ref.displayName().text());
    entry.node_id = FormatNodeId(ref.nodeId().nodeId());
    entry.node_class = NodeClassName(ref.nodeClass());
    if (recursive && depth > 1) {
      opcua::StatusCode child_status;
      entry.children = BrowseNode(client, ref.nodeId().nodeId(), true,
                                  depth - 1, child_status);
      if (child_status.isBad()) {
        entry.child_status = StatusToString(child_status);
      }
    }
    entries.push_back(std::move(entry));
  }
  return entries;
}

// A browse that comes back Bad reads like the tool failed, so name the likely
// cause the way ExplainAttributeIdInvalid does for reads. Only reached on the
// error path, so the extra read costs nothing in the good case.
std::string ExplainBrowseFailure(opcua::Client& client,
                                 const opcua::NodeId& node_id,
                                 opcua::StatusCode status) {
  if (status == UA_STATUSCODE_BADNODEIDUNKNOWN) {
    return "The server has no node with this NodeId. Check the namespace "
           "index — ns=2;i=1001 and i=1001 are different nodes, and namespace "
           "indices are per-server (read i=2255 for this server's list).";
  }
  if (status == UA_STATUSCODE_BADUSERACCESSDENIED) {
    return "The server refused this browse for the current identity. Try "
           "--username/--password, or browse a node the anonymous user can "
           "see.";
  }
  // Anything else: say what is definitely true — the request reached the
  // server and came back Bad, so this is the server's answer, not a silent
  // empty result.
  std::string hint =
      "The server rejected the browse; this is its answer, not an empty node. "
      "The connection is fine.";
  auto read_class = opcua::services::readAttribute(
      client, node_id, opcua::AttributeId::NodeClass,
      opcua::TimestampsToReturn::Neither);
  if (read_class && read_class->hasValue()) {
    hint += " The node exists and is a " +
            NodeClassName(static_cast<opcua::NodeClass>(
                read_class->value().scalar<int32_t>())) +
            " node.";
  }
  return hint;
}

}  // namespace

struct OpcuaClient::Impl {
  explicit Impl(SecurityOptions opts) : options(std::move(opts)) {
    if (!options.debug_file.empty()) {
      log_file.reset(std::fopen(options.debug_file.c_str(), "a"));
      if (log_file == nullptr) {
        throw std::runtime_error("Cannot open debug file: " +
                                 options.debug_file);
      }
    }
    opcua::ClientConfig config;
    config.setLogger(
        MakeLogFunction(options, log_file.get(), loading_certificate));
    config.setTimeout(static_cast<uint32_t>(options.timeout_seconds * 1000.0));
    // One publish request in flight instead of open62541's default ten. On
    // teardown the session is closed with deleteSubscriptions set, so every
    // queued publish request comes back BadNoSubscription and the client logs
    // a warning for each — ten lines of noise on the same stderr channel
    // `events` uses to report real problems. Nothing is lost by queueing less:
    // the server holds notifications in the monitored item queue until a
    // publish request is available and can answer a whole burst in one
    // response, so the only cost is a round trip of latency per publish cycle.
    config->outStandingPublishRequests = 1;
    if (!options.username.empty()) {
      config.setUserIdentityToken(
          opcua::UserNameIdentityToken(options.username, options.password));
    }
    client = std::make_unique<opcua::Client>(std::move(config));
  }

  // Applies the security options to the client's configuration. Called by
  // Connect rather than the constructor because `endpoints` uses the client
  // without a session, and GetEndpoints needs no security (OPC UA Part 4
  // §5.5.4).
  void ApplySecurity() {
    const SecuritySelection selection = SelectSecurity(options);
    UA_ClientConfig& config = *client->config().handle();
    if (!options.cert.empty()) {
      const ClientCertificate certificate =
          LoadClientCertificate(options.cert, options.key);
      std::vector<opcua::ByteString> trusted;
      if (!options.ca.empty()) {
        for (const std::string& der : LoadTrustList(options.ca)) {
          trusted.emplace_back(std::string_view(der));
        }
      }
      if (!certificate.application_uri.empty()) {
        UA_String_clear(&config.clientDescription.applicationUri);
        config.clientDescription.applicationUri =
            UA_String_fromChars(certificate.application_uri.c_str());
      }
      const opcua::ByteString der{
          std::string_view(certificate.certificate_der)};
      const opcua::ByteString key{std::string_view(certificate.private_key)};
      // The C function rather than the ClientConfig constructor that wraps it:
      // that one starts from a fresh configuration, and its log lines go to
      // stdout before our logger can be installed.
      loading_certificate = true;
      const opcua::StatusCode status(UA_ClientConfig_setDefaultEncryption(
          &config, *der.handle(), *key.handle(),
          trusted.empty() ? nullptr : trusted.front().handle(), trusted.size(),
          nullptr, 0));
      loading_certificate = false;
      if (status.isBad()) {
        throw std::runtime_error("Cannot use the certificate in " +
                                 options.cert + ": " + StatusToString(status));
      }
      // A policy the certificate does not suit, for instance because its key is
      // not an RSA one, is left out without an error. Say so here: later it
      // would look as if the server did not offer the policy.
      const bool usable =
          selection.policy_uri.empty()
              ? std::ranges::any_of(kSecurityPolicies,
                                    [&config](std::string_view name) {
                                      return HasSecurityPolicy(
                                          config, SecurityPolicyUri(name));
                                    })
              : HasSecurityPolicy(config, selection.policy_uri);
      if (!usable) {
        throw std::runtime_error(
            "The certificate in " + options.cert + " cannot be used with " +
            (options.policy.empty() ? "any supported security policy"
                                    : "security policy " + options.policy) +
            "; an RSA certificate is needed");
      }
      if (selection.mode == opcua::MessageSecurityMode::None) {
        // open62541 checks the server's certificate only when it opens a
        // secured channel, so --ca cannot help here.
        std::fputs(
            "warning: the password is encrypted, but for a server whose "
            "certificate is not checked; secure the connection and pass --ca "
            "to check it\n",
            stderr);
      } else if (options.ca.empty()) {
        std::fputs(
            "warning: the server's certificate is not checked; pass --ca=FILE "
            "to accept only certificates you trust\n",
            stderr);
      }
    } else if (!options.username.empty()) {
      // Without a certificate there is no way to encrypt the password, and
      // open62541 then refuses to send it unless told otherwise. The user asked
      // for this login, so it goes ahead, but not in silence.
      config.allowNonePolicyPassword = true;
      std::fputs(
          "warning: the password is not encrypted; pass --cert and --key to "
          "encrypt it\n",
          stderr);
    }
    client->config().setSecurityMode(selection.mode);
    UA_String_clear(&config.securityPolicyUri);
    if (!selection.policy_uri.empty()) {
      config.securityPolicyUri =
          UA_String_fromChars(selection.policy_uri.c_str());
    }
  }

  struct FileCloser {
    void operator()(std::FILE* file) const { std::fclose(file); }
  };

  SecurityOptions options;
  // Declared before `client` so the log destination outlives the client's
  // logger on destruction.
  std::unique_ptr<std::FILE, FileCloser> log_file;
  // Read by the client's logger, so it has to outlive the client too.
  bool loading_certificate = false;
  std::unique_ptr<opcua::Client> client;
};

OpcuaClient::OpcuaClient(SecurityOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}
OpcuaClient::~OpcuaClient() = default;

void OpcuaClient::Connect(const std::string& endpoint) {
  ValidateEndpointScheme(endpoint);
  impl_->ApplySecurity();
  try {
    impl_->client->connect(endpoint);
  } catch (const opcua::BadStatus& error) {
    std::string message = "Connect failed: " + StatusToString(error.code());
    if (error.code() == UA_STATUSCODE_BADIDENTITYTOKENREJECTED) {
      // open62541 also uses this status when it finds no matching endpoint, in
      // which case nobody rejected an identity.
      message +=
          "\n  Hint: either the server refused the login, or it offers no "
          "endpoint with the requested security mode, policy and login type. "
          "`opcua-cli endpoints` lists what it offers.";
    }
    throw std::runtime_error(message);
  }
}

void OpcuaClient::Disconnect() {
  impl_->client->disconnect();
}

BrowseResult OpcuaClient::Browse(const std::string& target,
                                 bool recursive,
                                 int depth) {
  const opcua::NodeId id = target.empty() || target == "/Objects"
                               ? opcua::NodeId(opcua::ObjectId::ObjectsFolder)
                               : ParseNodeId(target);
  opcua::StatusCode status;
  BrowseResult result;
  result.entries = BrowseNode(*impl_->client, id, recursive, depth, status);
  result.status = StatusToString(status);
  result.bad = status.isBad();
  if (result.bad) {
    result.hint = ExplainBrowseFailure(*impl_->client, id, status);
  }
  return result;
}

// Renders one DataValue into a ReadResult. Shared by the high-level Read and
// the low-level ReadTraced so the two cannot drift in how they report a value:
// the traced path exists to prove a header travels, and it is only evidence of
// that if its ordinary output is identical.
ReadResult RenderRead(opcua::Client& client,
                      const std::string& node_id_text,
                      const opcua::NodeId& node_id,
                      const std::string& attribute,
                      const opcua::DataValue& value,
                      opcua::StatusCode service_status) {
  ReadResult result;
  result.node_id = node_id_text;
  result.attribute = attribute;
  opcua::StatusCode status = service_status;
  if (!service_status.isBad()) {
    status = value.status();
    if (value.hasValue()) {
      result.value = VariantToString(value.value());
      result.elements = VariantToElements(value.value());
      result.json_value = VariantToJson(value.value());
      result.type = VariantTypeName(value.value());
    }
    if (value.hasSourceTimestamp()) {
      result.source_timestamp = DateTimeToString(value.sourceTimestamp());
    }
    if (value.hasServerTimestamp()) {
      result.server_timestamp = DateTimeToString(value.serverTimestamp());
    }
  }
  result.status = StatusToString(status);
  if (status == UA_STATUSCODE_BADATTRIBUTEIDINVALID) {
    result.hint = ExplainAttributeIdInvalid(client, node_id, attribute);
  }
  return result;
}

ReadResult OpcuaClient::Read(const std::string& node_id_text,
                             const std::string& attribute) {
  const opcua::NodeId node_id = ParseNodeId(node_id_text);
  const opcua::AttributeId attribute_id = AttributeId(attribute);
  auto data_value = opcua::services::readAttribute(
      *impl_->client, node_id, attribute_id, opcua::TimestampsToReturn::Both);

  if (!data_value) {
    return RenderRead(*impl_->client, node_id_text, node_id, attribute,
                      opcua::DataValue{}, data_value.code());
  }
  return RenderRead(*impl_->client, node_id_text, node_id, attribute,
                    data_value.value(), opcua::StatusCode{UA_STATUSCODE_GOOD});
}

ReadResult OpcuaClient::ReadTraced(const std::string& node_id_text,
                                   const std::string& attribute,
                                   const TraceContext& trace,
                                   std::string* encoded_header_hex) {
  const opcua::NodeId node_id = ParseNodeId(node_id_text);
  const EncodedAdditionalHeader header = EncodeAdditionalHeader(trace);
  if (encoded_header_hex != nullptr) {
    *encoded_header_hex = ToHex(header.full);
  }

  UA_ReadValueId node_to_read;
  UA_ReadValueId_init(&node_to_read);
  // Borrowed, not copied — and that is why the request is never cleared.
  // UA_ReadRequest_clear would walk into `node_id`'s storage and into the
  // ByteString below, neither of which this request owns.
  node_to_read.nodeId = *node_id.handle();
  node_to_read.attributeId = static_cast<UA_UInt32>(AttributeId(attribute));

  UA_ReadRequest request;
  UA_ReadRequest_init(&request);
  request.nodesToRead = &node_to_read;
  request.nodesToReadSize = 1;
  request.timestampsToReturn = UA_TIMESTAMPSTORETURN_BOTH;
  // The whole reason this low-level path exists: opcua::services::readAttribute
  // builds the RequestHeader itself and exposes no extension slot. Here the
  // slot is ours; the stack fills in authenticationToken, timestamp,
  // requestHandle and timeoutHint on the way out and leaves it alone.
  UA_ExtensionObject& additional_header =
      request.requestHeader.additionalHeader;
  additional_header.encoding = UA_EXTENSIONOBJECT_ENCODED_BYTESTRING;
  additional_header.content.encoded.typeId =
      UA_NODEID_NUMERIC(0, kAdditionalParametersEncodingId);
  additional_header.content.encoded.body.data =
      const_cast<UA_Byte*>(header.body.data());
  additional_header.content.encoded.body.length = header.body.size();

  UA_ReadResponse response =
      UA_Client_Service_read(impl_->client->handle(), request);

  const opcua::StatusCode service_status =
      response.responseHeader.serviceResult;
  ReadResult result;
  if (!service_status.isBad() && response.resultsSize == 1) {
    result = RenderRead(*impl_->client, node_id_text, node_id, attribute,
                        opcua::asWrapper<opcua::DataValue>(response.results[0]),
                        opcua::StatusCode{UA_STATUSCODE_GOOD});
  } else {
    // A Bad serviceResult is the answer that matters here. A server that
    // rejected the header outright fails the whole service call rather than
    // any one node, so this must stay visible instead of rendering as a node
    // with no value.
    result = RenderRead(
        *impl_->client, node_id_text, node_id, attribute, opcua::DataValue{},
        service_status.isBad()
            ? service_status
            : opcua::StatusCode{UA_STATUSCODE_BADUNEXPECTEDERROR});
  }
  UA_ReadResponse_clear(&response);
  return result;
}

WriteResult OpcuaClient::Write(const std::string& node_id_text,
                               const std::string& value,
                               const std::string& type) {
  const opcua::NodeId node_id = ParseNodeId(node_id_text);
  opcua::StatusCode status = opcua::services::writeValue(
      *impl_->client, node_id, MakeVariant(value, type));
  return {node_id_text, value, type.empty() ? "Int32" : type,
          StatusToString(status), status.isBad()};
}

std::vector<EndpointInfo> OpcuaClient::Endpoints(const std::string& endpoint) {
  ValidateEndpointScheme(endpoint);
  std::vector<EndpointInfo> result;
  for (const auto& endpoint_description :
       impl_->client->getEndpoints(endpoint)) {
    EndpointInfo info;
    info.endpoint_url = ToString(endpoint_description.endpointUrl());
    info.security_policy = ToString(endpoint_description.securityPolicyUri());
    info.security_mode = SecurityModeName(endpoint_description.securityMode());
    for (const auto& token : endpoint_description.userIdentityTokens()) {
      info.user_token_policies.push_back(UserTokenName(token.tokenType()));
    }
    for (const auto& url : endpoint_description.server().discoveryUrls()) {
      info.discovery_urls.push_back(ToString(url));
    }
    result.push_back(std::move(info));
  }
  return result;
}

std::vector<ReadResult> OpcuaClient::Poll(const std::string& node_id,
                                          std::uint64_t interval_ms,
                                          bool once) {
  std::vector<ReadResult> values;
  do {
    values.push_back(Read(node_id, "Value"));
    if (once) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms));
  } while (true);
  return values;
}

namespace {

// Parses one --select entry into a browse path below BaseEventType.
// "Message" -> {0:Message}; "2:Vendor/Code" -> {2:Vendor, 0:Code}. The
// namespace prefix defaults to 0 because the fields worth selecting by default
// are the BaseEventType ones, which all live in the OPC UA namespace.
std::vector<opcua::QualifiedName> ParseEventFieldPath(
    const std::string& field) {
  std::vector<opcua::QualifiedName> path;
  std::size_t start = 0;
  while (true) {
    const auto slash = field.find('/', start);
    std::string part = field.substr(
        start, slash == std::string::npos ? std::string::npos : slash - start);
    if (part.empty()) {
      throw std::runtime_error("Invalid event field '" + field +
                               "' (expected NAME, NS:NAME or A/B)");
    }
    opcua::NamespaceIndex ns = 0;
    const auto colon = part.find(':');
    if (colon != std::string::npos) {
      const std::string prefix = part.substr(0, colon);
      if (prefix.empty() ||
          prefix.find_first_not_of("0123456789") != std::string::npos) {
        throw std::runtime_error("Invalid namespace prefix in event field '" +
                                 field +
                                 "' (expected NS:NAME with NS numeric)");
      }
      ns = static_cast<opcua::NamespaceIndex>(std::stoul(prefix));
      part = part.substr(colon + 1);
    }
    path.emplace_back(ns, part);
    if (slash == std::string::npos) {
      return path;
    }
    start = slash + 1;
  }
}

// Renders one event field. Kept apart from VariantToString so that an absent
// value reads "<null>" rather than the lowercase "null" a read prints: on an
// event line every field is a name=value pair, and the whole point of this
// command is that a missing EventId stands out.
EventField MakeEventField(const std::string& name,
                          const opcua::Variant& value) {
  EventField field;
  field.name = name;
  field.type = VariantTypeName(value);
  if (IsNullVariant(value)) {
    field.value = "<null>";
    field.json_value = boost::json::value();
    return field;
  }
  field.value = VariantToString(value);
  field.json_value = VariantToJson(value);
  return field;
}

// Per-select-clause results from the server's EventFilterResult (OPC UA Part 4
// §7.22.4.2). A clause the server answers Bad for still occupies its slot in
// every notification, filled with a null — indistinguishable from the server
// reporting a genuinely null field unless the rejection is reported here.
std::vector<std::string> CollectRejectedSelectClauses(
    const opcua::ExtensionObject& filter_result,
    const std::vector<std::string>& fields) {
  std::vector<std::string> rejected;
  // Compared against the raw UA type rather than decodedData<T>() because
  // UA_EventFilterResult has no open62541pp wrapper to look up.
  if (filter_result.decodedType() != &UA_TYPES[UA_TYPES_EVENTFILTERRESULT]) {
    return rejected;
  }
  const auto* result =
      static_cast<const UA_EventFilterResult*>(filter_result.decodedData());
  for (std::size_t i = 0; i < result->selectClauseResultsSize; ++i) {
    const opcua::StatusCode status(result->selectClauseResults[i]);
    if (!status.isBad()) {
      continue;
    }
    const std::string name =
        i < fields.size() ? fields[i] : ("clause " + std::to_string(i));
    rejected.push_back(name + ": " + StatusToString(status));
  }
  return rejected;
}

// Best-effort pre-flight. A node whose EventNotifier attribute is missing, or
// has the SubscribeToEvents bit clear (OPC UA Part 3 §5.6.2), will never send
// an event; without this the user watches an idle terminal and cannot tell
// that apart from a quiet server. Returns a warning, not an error, because the
// authoritative answer is the CreateMonitoredItems status below and a server
// that misreports its own attribute may still deliver.
std::string CheckEventNotifier(opcua::Client& client,
                               const opcua::NodeId& node,
                               const std::string& node_id_text) {
  auto value = opcua::services::readAttribute(
      client, node, opcua::AttributeId::EventNotifier,
      opcua::TimestampsToReturn::Neither);
  if (!value || !value->hasValue() || !value->value().isType<UA_Byte>()) {
    // Deliberately weaker than the SubscribeToEvents case below: servers that
    // do not expose the attribute at all still accept an event subscription
    // and deliver — an aggregating proxy answering BadAttributeIdInvalid for
    // EventNotifier on i=2253 was observed doing exactly that. Saying more
    // than "watch out" here would be wrong.
    return node_id_text +
           " does not expose a readable EventNotifier attribute. Some servers "
           "omit it and still deliver events, so this is not conclusive — but "
           "if nothing arrives, that is the first thing to suspect.";
  }
  const auto bits = value->value().scalar<UA_Byte>();
  if ((bits & static_cast<UA_Byte>(opcua::EventNotifier::SubscribeToEvents)) ==
      0) {
    return node_id_text + " has EventNotifier=" + std::to_string(bits) +
           " with the SubscribeToEvents bit clear (OPC UA Part 3 §5.6.2): the "
           "server does not offer event subscriptions on this node.";
  }
  return {};
}

// A rejected event monitored item reads like a broken tool, but it is usually
// the server correctly refusing: either the node raises no events, or it will
// not serve the requested EventFilter. Say which, in the style of
// ExplainAttributeIdInvalid.
std::string ExplainEventSubscribeFailure(
    const std::string& node_id_text,
    opcua::StatusCode status,
    const std::vector<std::string>& rejected) {
  std::string message = "Event subscription on " + node_id_text +
                        " rejected: " + StatusToString(status);
  switch (status.get()) {
    case UA_STATUSCODE_BADATTRIBUTEIDINVALID:
    case UA_STATUSCODE_BADNODEATTRIBUTESINVALID:
    case UA_STATUSCODE_BADNOTSUPPORTED:
      message +=
          "\n  Hint: this node has no EventNotifier attribute, so it raises no "
          "events — the server rejected the request, the connection is fine.\n"
          "  Every server exposes the Server object i=2253 as an event "
          "notifier; try that, or browse for a node whose EventNotifier has "
          "the SubscribeToEvents bit set.";
      break;
    case UA_STATUSCODE_BADEVENTFILTERINVALID:
    case UA_STATUSCODE_BADMONITOREDITEMFILTERINVALID:
    case UA_STATUSCODE_BADMONITOREDITEMFILTERUNSUPPORTED:
    case UA_STATUSCODE_BADFILTERNOTALLOWED:
      message +=
          "\n  Hint: the server rejected the EventFilter, not the connection. "
          "Restrict --select to fields this\n"
          "  server's event types define; the BaseEventType set (OPC UA Part 5 "
          "§6.4.2) is the safe default.";
      break;
    default:
      break;
  }
  for (const auto& field : rejected) {
    message += "\n  Rejected select clause " + field;
  }
  return message;
}

std::optional<std::string> ExtractValuePreview(const opcua::DataValue& dv) {
  if (!dv.hasValue()) {
    return std::nullopt;
  }
  std::string text = VariantToString(dv.value());
  constexpr std::size_t kMaxPreview = 120;
  if (text.size() > kMaxPreview) {
    text = text.substr(0, kMaxPreview) + "…";
  }
  return text;
}

// The structural attributes read for every node, in this fixed order. Value
// is appended only when the caller opts in (it can block on device I/O), so
// it always occupies the last slot when present.
constexpr opcua::AttributeId kStructuralAttributes[] = {
    opcua::AttributeId::NodeClass,   opcua::AttributeId::BrowseName,
    opcua::AttributeId::DisplayName, opcua::AttributeId::Description,
    opcua::AttributeId::DataType,    opcua::AttributeId::ValueRank,
    opcua::AttributeId::IsAbstract,  opcua::AttributeId::Symmetric,
    opcua::AttributeId::InverseName,
};
constexpr std::size_t kValueSlot = std::size(kStructuralAttributes);

// Reads, in a single Read request, the structural attributes that any node
// class might carry (plus Value when include_value is set). Attributes that do
// not apply to the node return a Bad status and are left unset by the caller.
std::vector<opcua::DataValue> ReadNodeAttributes(opcua::Client& client,
                                                 const opcua::NodeId& id,
                                                 bool include_value) {
  std::vector<opcua::ReadValueId> to_read;
  to_read.reserve(std::size(kStructuralAttributes) + 1);
  for (const auto attribute : kStructuralAttributes) {
    to_read.emplace_back(id, attribute);
  }
  if (include_value) {
    to_read.emplace_back(id, opcua::AttributeId::Value);
  }
  opcua::ReadResponse response = opcua::services::read(
      client, to_read, opcua::TimestampsToReturn::Neither);
  std::vector<opcua::DataValue> results;
  for (auto& value : response.results()) {
    results.emplace_back(value);
  }
  return results;
}

}  // namespace

std::vector<std::string> DefaultEventFields() {
  return {"EventId", "EventType",   "SourceNode", "SourceName",
          "Time",    "ReceiveTime", "Message",    "Severity"};
}

void OpcuaClient::SubscribeEvents(
    const std::string& node_id_text,
    const std::vector<std::string>& fields,
    std::optional<double> duration_seconds,
    std::optional<std::uint64_t> count,
    const std::function<void(const EventSubscriptionInfo&)>& on_ready,
    const std::function<void(const EventNotification&)>& on_event) {
  opcua::Client& client = *impl_->client;
  const opcua::NodeId node = ParseNodeId(node_id_text);
  if (fields.empty()) {
    throw std::runtime_error(
        "Event subscription needs at least one select "
        "clause (--select=EventId,Message,...)");
  }

  std::vector<opcua::SimpleAttributeOperand> select_clauses;
  select_clauses.reserve(fields.size());
  for (const auto& field : fields) {
    // Every clause is rooted at BaseEventType: a select clause names the type
    // that *defines* the field, and BaseEventType is the supertype of every
    // event type, so its fields resolve on any concrete event a server sends
    // (OPC UA Part 4 §7.7.4.5).
    select_clauses.emplace_back(
        opcua::NodeId(opcua::ObjectTypeId::BaseEventType),
        ParseEventFieldPath(field), opcua::AttributeId::Value);
  }
  // An empty where clause means "no filtering": report every event the node
  // raises. Narrowing by event type or severity is the server's job to support
  // and not what this command is for.
  const opcua::EventFilter event_filter(select_clauses, opcua::ContentFilter{});

  EventSubscriptionInfo info;
  info.warning = CheckEventNotifier(client, node, node_id_text);

  const auto subscription = opcua::services::createSubscription(
      client, opcua::SubscriptionParameters{}, true, {}, {});
  const opcua::StatusCode subscription_status =
      subscription.responseHeader().serviceResult();
  if (subscription_status.isBad()) {
    throw std::runtime_error("CreateSubscription failed: " +
                             StatusToString(subscription_status));
  }
  const opcua::IntegerId subscription_id = subscription.subscriptionId();

  // False once this function is being left. Shared with the callback, because
  // when the server does not answer the deletion below, the client keeps the
  // subscription and may still call it from its destructor.
  const auto active = std::make_shared<bool>(true);

  // Delete the subscription on every exit path, including the throw below: a
  // server keeps it alive for lifetimeCount publishing cycles otherwise, and a
  // diagnostic tool run in a loop should not leave a trail of them.
  struct SubscriptionGuard {
    ~SubscriptionGuard() {
      *active = false;
      static_cast<void>(opcua::services::deleteSubscription(client, id));
    }
    opcua::Client& client;
    opcua::IntegerId id;
    std::shared_ptr<bool> active;
  } guard{client, subscription_id, active};

  opcua::MonitoringParametersEx parameters;
  parameters.filter = opcua::ExtensionObject(event_filter);
  // Sampling does not apply to event items — the server queues events as they
  // are raised (OPC UA Part 4 §5.12.1.3) — so ask for the fastest practical
  // rate rather than leaving the data-change default of 250 ms.
  parameters.samplingInterval = 0.0;
  // The default queue size of 1 discards every event but the newest between
  // publishes, which would hide exactly the bursts worth diagnosing.
  parameters.queueSize = 1000;

  std::uint64_t received = 0;
  std::string callback_error;
  const auto result = opcua::services::createMonitoredItemEvent(
      client, subscription_id, {node, opcua::AttributeId::EventNotifier},
      opcua::MonitoringMode::Reporting, parameters,
      [&, active](opcua::IntegerId, opcua::IntegerId,
                  opcua::Span<const opcua::Variant> event_fields) {
        if (!*active) {
          return;
        }
        // This runs inside open62541's C callback: an exception escaping here
        // would unwind through C frames, so failures are recorded and the run
        // loop below ends on them instead.
        try {
          EventNotification notification;
          notification.sequence = ++received;
          notification.fields.reserve(fields.size());
          for (std::size_t i = 0; i < fields.size(); ++i) {
            // A server may return fewer fields than clauses; the missing ones
            // are null, exactly as a field it declined to fill would be.
            static const opcua::Variant kAbsent;
            notification.fields.push_back(MakeEventField(
                fields[i],
                i < event_fields.size() ? event_fields[i] : kAbsent));
          }
          on_event(notification);
        } catch (const std::exception& error) {
          callback_error = error.what();
        }
      });

  info.rejected_fields =
      CollectRejectedSelectClauses(result.filterResult(), fields);
  const opcua::StatusCode item_status = result.statusCode();
  if (item_status.isBad()) {
    // The pre-flight finding is reported here too: on this path on_ready never
    // runs, and "the filter was refused" plus "this node raises no events
    // anyway" are different problems the user should not have to rediscover.
    std::string message = ExplainEventSubscribeFailure(
        node_id_text, item_status, info.rejected_fields);
    if (!info.warning.empty()) {
      message += "\n  Note: " + info.warning;
    }
    throw std::runtime_error(message);
  }

  info.subscription_id = subscription_id;
  info.monitored_item_id = result.monitoredItemId();
  info.publishing_interval_ms = subscription.revisedPublishingInterval();
  on_ready(info);

  // Same self-termination contract as `watch`: --duration is wall-clock
  // seconds, --count is an event count, whichever is reached first ends the
  // run, and without either it runs until interrupted. Neither is --timeout,
  // which is the connect/request timeout.
  using Clock = std::chrono::steady_clock;
  std::optional<Clock::time_point> deadline;
  if (duration_seconds) {
    deadline =
        Clock::now() + std::chrono::duration_cast<Clock::duration>(
                           std::chrono::duration<double>(*duration_seconds));
  }
  // Iterate in short slices rather than one long network wait, so --duration
  // and --count take effect promptly instead of only when a publish arrives.
  constexpr std::int64_t kSliceMs = 100;
  while (callback_error.empty() && (!count || received < *count)) {
    std::int64_t slice = kSliceMs;
    if (deadline) {
      const auto remaining =
          std::chrono::duration_cast<std::chrono::milliseconds>(*deadline -
                                                                Clock::now())
              .count();
      if (remaining <= 0) {
        break;
      }
      slice = std::min(remaining, kSliceMs);
    }
    client.runIterate(static_cast<std::uint16_t>(slice));
  }

  if (!callback_error.empty()) {
    throw std::runtime_error(callback_error);
  }
}

void OpcuaClient::SubscribeValues(
    const std::vector<std::string>& node_ids,
    std::optional<double> duration_seconds,
    const std::function<void(std::uint32_t,
                             const std::vector<std::uint32_t>&,
                             const std::vector<std::string>&)>& on_ready,
    std::vector<std::uint64_t>& counts,
    std::vector<double>& last_seen_seconds,
    std::vector<char>& server_deleted) {
  opcua::Client& client = *impl_->client;

  // The client library calls the delete callbacks for every way an item can
  // disappear, our own clean-up at the end and an item the server refused to
  // create included. Only what happens while `collecting` is the server's
  // doing.
  //
  // Shared with the callbacks, never captured by reference: when the server
  // does not answer the deletion below, the client keeps the subscription and
  // calls them from its destructor, long after this function has returned.
  struct State {
    bool collecting = false;
    bool subscription_lost = false;
    std::vector<std::uint64_t> counts;
    std::vector<double> last_seen_seconds;
    std::vector<char> server_deleted;
  };
  const auto state = std::make_shared<State>();
  state->counts.assign(node_ids.size(), 0);
  state->last_seen_seconds.assign(node_ids.size(), -1.0);
  state->server_deleted.assign(node_ids.size(), 0);

  // A server that drops the subscription by itself says so with a
  // StatusChangeNotification (OPC UA Part 4 §7.25.4).
  // https://reference.opcfoundation.org/Core/Part4/v105/docs/7.25.4
  const auto subscription = opcua::services::createSubscription(
      client, opcua::SubscriptionParameters{}, true,
      [state](opcua::IntegerId, opcua::StatusChangeNotification&) {
        state->subscription_lost = true;
      },
      {});
  const opcua::StatusCode subscription_status =
      subscription.responseHeader().serviceResult();
  if (subscription_status.isBad()) {
    throw std::runtime_error("CreateSubscription failed: " +
                             StatusToString(subscription_status));
  }
  const opcua::IntegerId subscription_id = subscription.subscriptionId();

  // Delete the subscription on every exit path, so an interrupted run does not
  // leave the server publishing into nothing.
  struct Guard {
    ~Guard() {
      state->collecting = false;
      opcua::services::deleteSubscription(client, id);
    }
    opcua::Client& client;
    opcua::IntegerId id;
    std::shared_ptr<State> state;
  } guard{client, subscription_id, state};

  using Clock = std::chrono::steady_clock;
  const auto started = Clock::now();

  std::vector<std::uint32_t> item_ids(node_ids.size(), 0);
  std::vector<std::string> item_errors(node_ids.size());

  for (std::size_t i = 0; i < node_ids.size(); ++i) {
    opcua::MonitoringParametersEx parameters;
    // Ask for the server's fastest practical rate; the default 250 ms would
    // blur a stall that starts within a second or two.
    parameters.samplingInterval = 0.0;
    parameters.queueSize = 100;
    const auto result = opcua::services::createMonitoredItemDataChange(
        client, subscription_id,
        {ParseNodeId(node_ids[i]), opcua::AttributeId::Value},
        opcua::MonitoringMode::Reporting, parameters,
        [state, i, started](opcua::IntegerId, opcua::IntegerId,
                            const opcua::DataValue&) {
          // Runs inside open62541's C callback: keep it to arithmetic, since an
          // exception here would unwind through C frames.
          ++state->counts[i];
          state->last_seen_seconds[i] =
              std::chrono::duration<double>(Clock::now() - started).count();
        },
        [state, i](opcua::IntegerId, opcua::IntegerId) {
          if (state->collecting) {
            state->server_deleted[i] = 1;
          }
        });
    const opcua::StatusCode item_status = result.statusCode();
    if (item_status.isBad()) {
      item_errors[i] = StatusToString(item_status);
    } else {
      item_ids[i] = result.monitoredItemId();
    }
  }

  on_ready(subscription_id, item_ids, item_errors);
  state->collecting = true;

  std::optional<Clock::time_point> deadline;
  if (duration_seconds) {
    deadline = started + std::chrono::duration_cast<Clock::duration>(
                             std::chrono::duration<double>(*duration_seconds));
  }
  constexpr std::int64_t kSliceMs = 100;
  for (;;) {
    std::int64_t slice = kSliceMs;
    if (deadline) {
      const auto remaining =
          std::chrono::duration_cast<std::chrono::milliseconds>(*deadline -
                                                                Clock::now())
              .count();
      if (remaining <= 0) {
        break;
      }
      slice = std::min(remaining, kSliceMs);
    }
    client.runIterate(static_cast<std::uint16_t>(slice));
  }

  if (state->subscription_lost) {
    for (std::size_t i = 0; i < node_ids.size(); ++i) {
      if (item_errors[i].empty()) {
        state->server_deleted[i] = 1;
      }
    }
  }
  counts = state->counts;
  last_seen_seconds = state->last_seen_seconds;
  server_deleted = state->server_deleted;
}

NodesetDump OpcuaClient::DumpNodeset(const std::string& root_node,
                                     std::optional<int> namespace_filter,
                                     std::size_t max_nodes,
                                     bool include_values) {
  opcua::Client& client = *impl_->client;
  NodesetDump dump;

  // Server namespace array (i=2255): index 0 is the OPC UA namespace, so the
  // emitted list starts at index 1.
  auto ns_value = opcua::services::readAttribute(
      client, opcua::NodeId(0, 2255), opcua::AttributeId::Value,
      opcua::TimestampsToReturn::Neither);
  if (ns_value && ns_value->hasValue() && ns_value->value().isArray()) {
    const auto uris = ns_value->value().array<opcua::String>();
    for (std::size_t i = 1; i < uris.size(); ++i) {
      dump.namespace_uris.emplace_back(ToString(uris[i]));
    }
  }

  std::deque<opcua::NodeId> queue;
  std::unordered_set<std::string> visited;
  const opcua::NodeId root = ParseNodeId(root_node);
  queue.push_back(root);
  visited.insert(FormatNodeId(root));

  while (!queue.empty() && dump.nodes.size() < max_nodes) {
    const opcua::NodeId id = queue.front();
    queue.pop_front();

    // Forward references from this node (all reference types, subtypes
    // included): these define the node's place in the hierarchy and feed the
    // crawl frontier.
    opcua::BrowseDescription description(
        id, opcua::BrowseDirection::Forward, opcua::ReferenceTypeId::References,
        true, opcua::NodeClass::Unspecified, opcua::BrowseResultMask::All);
    auto refs = opcua::services::browseAll(client, description);

    const auto attributes = ReadNodeAttributes(client, id, include_values);
    if (attributes.size() < kValueSlot || !attributes[0].hasValue()) {
      if (id == root) {
        // Nothing can be reached without the root, and an empty file would
        // pass for a server without nodes.
        throw std::runtime_error("Cannot read the root node " + root_node +
                                 ": " + StatusToString(refs.code()));
      }
      // Could not read even the NodeClass: skip (e.g. a dangling reference
      // target that is not a real node).
      continue;
    }

    NodesetNode node;
    node.node_id = FormatNodeId(id);
    node.node_class = NodeClassName(
        static_cast<opcua::NodeClass>(attributes[0].value().scalar<int32_t>()));
    if (attributes[1].hasValue()) {
      const auto browse = attributes[1].value().scalar<opcua::QualifiedName>();
      node.browse_ns = browse.namespaceIndex();
      node.browse_name = ToString(browse.name());
    }
    if (attributes[2].hasValue()) {
      node.display_name =
          ToString(attributes[2].value().scalar<opcua::LocalizedText>().text());
    }
    if (attributes[3].hasValue()) {
      node.description =
          ToString(attributes[3].value().scalar<opcua::LocalizedText>().text());
    }
    if (attributes[4].hasValue()) {
      node.data_type =
          FormatNodeId(attributes[4].value().scalar<opcua::NodeId>());
    }
    if (attributes[5].hasValue()) {
      node.value_rank = attributes[5].value().scalar<int32_t>();
    }
    if (attributes[6].hasValue()) {
      node.is_abstract = attributes[6].value().scalar<bool>();
    }
    if (attributes[7].hasValue()) {
      node.symmetric = attributes[7].value().scalar<bool>();
    }
    if (attributes[8].hasValue()) {
      node.inverse_name =
          ToString(attributes[8].value().scalar<opcua::LocalizedText>().text());
    }
    if (include_values && attributes.size() > kValueSlot) {
      node.value_preview = ExtractValuePreview(attributes[kValueSlot]);
    }

    for (const auto& ref : refs.value()) {
      if (!ref.isForward()) {
        continue;
      }
      NodesetReference reference;
      reference.reference_type = FormatNodeId(ref.referenceTypeId());
      reference.target = FormatNodeId(ref.nodeId().nodeId());
      node.references.push_back(std::move(reference));

      // Enqueue local, not-yet-seen targets. A null target (i=0) is never a
      // real node, so browsing/reading it is pointless — and it can fail-stop
      // servers that assert on a null routed NodeId, so never crawl into it.
      // GUID identifiers are skipped (BrowseNode does the same) because they
      // are not addressable here.
      if (ref.nodeId().isLocal() && !ref.nodeId().nodeId().isNull() &&
          ref.nodeId().nodeId().identifierType() != opcua::NodeIdType::Guid) {
        const std::string target = FormatNodeId(ref.nodeId().nodeId());
        if (visited.insert(target).second) {
          queue.push_back(ref.nodeId().nodeId());
        }
      }
    }

    const bool in_scope =
        !namespace_filter ||
        id.namespaceIndex() ==
            static_cast<opcua::NamespaceIndex>(*namespace_filter);
    if (in_scope) {
      dump.nodes.push_back(std::move(node));
    }
  }

  return dump;
}

std::string StatusToString(std::uint32_t status_code) {
  return StatusToString(opcua::StatusCode(status_code));
}
