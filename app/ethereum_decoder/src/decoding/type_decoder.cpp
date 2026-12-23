#include "../include/json/json_decoder.h"
#include "../include/crypto/type_decoder.h"
#include "../include/utils.h"
#include <algorithm>
#include <sstream>

namespace ethereum_decoder {

namespace {
// Read budget in 32-byte words for the payload being decoded (0 = unlimited). Every read goes through
// readBytes32, so this caps the total work of one decodeValues call at a small multiple of the payload,
// however array offsets and length words are arranged (overlapping or nested dynamic data included).
thread_local size_t g_wordBudget = 0;
thread_local bool g_budgetActive = false;

struct ReadBudget {
    explicit ReadBudget(size_t payloadHexChars) : outer(g_budgetActive), saved(g_wordBudget) {
        if (!outer) {
            g_budgetActive = true;
            g_wordBudget = 4 * (payloadHexChars / 64) + 16;
        }
    }
    ~ReadBudget() {
        if (!outer) {
            g_budgetActive = false;
            g_wordBudget = saved;
        }
    }
    bool outer;
    size_t saved;
};

// "bytes<N>" with 1 <= N <= 32 -> N, else 0 (replaces a std::regex built on every call)
size_t fixedBytesLength(const std::string& type) {
    if (type.size() <= 5 || type.compare(0, 5, "bytes") != 0) return 0;
    size_t n = 0;
    for (size_t i = 5; i < type.size(); ++i) {
        if (type[i] < '0' || type[i] > '9') return 0;
        n = n * 10 + static_cast<size_t>(type[i] - '0');
        if (n > 32) return 0;
    }
    return n;
}
}  // namespace

DecodedValue TypeDecoder::decodeValue(const std::string& type, const std::string& hexData, size_t& offset) {
    // offsets index into the un-prefixed hex string; avoid copying the whole payload for every value
    std::string stripped;
    const bool prefixed = hexData.size() >= 2 && hexData[0] == '0' && (hexData[1] == 'x' || hexData[1] == 'X');
    if (prefixed) stripped = hexData.substr(2);
    const std::string& cleanData = prefixed ? stripped : hexData;

    // Tuples, arrays of tuples and nested arrays: rendered as JSON. A dynamic value is decoded at its tail
    // position (offset points there); a static one in place, consuming its head words.
    if (needsJsonDecoding(type)) {
        RawJson raw;
        appendJsonAt(type, cleanData, offset, raw.json, 0);
        if (!isDynamicType(type)) {
            offset += 64 * headWords(type);
        }
        return raw;
    }
    
    // Handle arrays first: "uint256[]" also starts with "uint"
    if (!type.empty() && type.back() == ']') {
        auto [elementType, arrayLength] = parseArrayType(type);
        if (elementType.empty()) {
            throw std::runtime_error("Unsupported type: " + type);
        }
        auto arrayValues = decodeArray(elementType, cleanData, offset, arrayLength);
        std::vector<std::string> stringArray;
        stringArray.reserve(arrayValues.size());
        static const char* HEX = "0123456789abcdef";
        for (const auto& val : arrayValues) {
            if (const auto* s = std::get_if<std::string>(&val)) {
                stringArray.push_back(*s);
            } else if (const auto* b = std::get_if<bool>(&val)) {
                stringArray.push_back(*b ? "true" : "false");
            } else if (const auto* bytes = std::get_if<std::vector<uint8_t>>(&val)) {
                std::string h = "0x";
                for (uint8_t x : *bytes) {
                    h += HEX[x >> 4];
                    h += HEX[x & 15];
                }
                stringArray.push_back(std::move(h));
            }
        }
        return stringArray;
    }

    // Handle address type
    if (type == "address") {
        return decodeAddress(cleanData, offset);
    }
    
    // Handle uint types
    if (type.find("uint") == 0) {
        return decodeUint256(cleanData, offset);
    }
    
    // Handle int types
    if (type.find("int") == 0 && type.find("uint") != 0) {
        return decodeInt256(cleanData, offset);
    }
    
    // Handle bool type
    if (type == "bool") {
        return decodeBool(cleanData, offset);
    }
    
    // Handle fixed bytes types (bytes1, bytes2, ..., bytes32)
    if (size_t length = fixedBytesLength(type)) {
        return decodeBytes(cleanData, offset, length);
    }
    
    // Handle dynamic bytes
    if (type == "bytes") {
        return decodeBytes(cleanData, offset, 0);
    }
    
    // Handle string
    if (type == "string") {
        return decodeString(cleanData, offset);
    }
    
    throw std::runtime_error("Unsupported type: " + type);
}

std::vector<DecodedValue> TypeDecoder::decodeValues(const std::vector<std::string>& types, const std::string& hexData) {
    std::vector<DecodedValue> values(types.size()); // Pre-allocate with correct size
    std::string cleanData = Utils::removeHexPrefix(hexData);
    ReadBudget budget(cleanData.size());
    size_t offset = 0;
    
    // First pass: decode static types and collect dynamic offsets
    std::vector<size_t> dynamicOffsets;
    std::vector<size_t> dynamicIndices;
    
    for (size_t i = 0; i < types.size(); i++) {
        if (isDynamicType(types[i])) {
            // Read the offset for dynamic data
            std::string offsetHex = readBytes32(cleanData, offset);
            size_t dynamicOffset = std::stoull(offsetHex, nullptr, 16) * 2; // Convert to hex char offset
            dynamicOffsets.push_back(dynamicOffset);
            dynamicIndices.push_back(i);
            values[i] = ""; // Placeholder
        } else {
            values[i] = decodeValue(types[i], cleanData, offset);
        }
    }
    
    // Second pass: decode dynamic types
    for (size_t i = 0; i < dynamicIndices.size(); i++) {
        size_t index = dynamicIndices[i];
        size_t dynamicOffset = dynamicOffsets[i];
        values[index] = decodeValue(types[index], cleanData, dynamicOffset);
    }
    
    return values;
}

std::string TypeDecoder::decodeAddress(const std::string& hexData, size_t& offset) {
    std::string bytes32 = readBytes32(hexData, offset);
    // Address is the last 20 bytes (40 hex chars) of the 32-byte value
    return "0x" + bytes32.substr(24);
}

std::string TypeDecoder::decodeUint256(const std::string& hexData, size_t& offset) {
    std::string bytes32 = readBytes32(hexData, offset);
    return Utils::hexToDecimal(bytes32);
}

std::string TypeDecoder::decodeInt256(const std::string& hexData, size_t& offset) {
    std::string bytes32 = readBytes32(hexData, offset);
    
    // Check if negative (first bit is 1)
    if (bytes32[0] >= '8') {
        // Convert two's complement
        std::string inverted;
        for (char c : bytes32) {
            int val = (c >= '0' && c <= '9') ? (c - '0') : 
                     (c >= 'a' && c <= 'f') ? (c - 'a' + 10) :
                     (c >= 'A' && c <= 'F') ? (c - 'A' + 10) : 0;
            int inv = 15 - val;
            inverted += (inv < 10) ? ('0' + inv) : ('a' + inv - 10);
        }
        
        // Add 1
        bool carry = true;
        for (int i = inverted.length() - 1; i >= 0 && carry; i--) {
            char c = inverted[i];
            int val = (c >= '0' && c <= '9') ? (c - '0') : 
                     (c >= 'a' && c <= 'f') ? (c - 'a' + 10) : 0;
            val++;
            if (val > 15) {
                val = 0;
            } else {
                carry = false;
            }
            inverted[i] = (val < 10) ? ('0' + val) : ('a' + val - 10);
        }
        
        return "-" + Utils::hexToDecimal(inverted);
    }
    
    return Utils::hexToDecimal(bytes32);
}

bool TypeDecoder::decodeBool(const std::string& hexData, size_t& offset) {
    std::string bytes32 = readBytes32(hexData, offset);
    return bytes32 != std::string(64, '0');
}

std::vector<uint8_t> TypeDecoder::decodeBytes(const std::string& hexData, size_t& offset, size_t length) {
    if (length > 0) {
        // Fixed-size bytes
        std::string bytes32 = readBytes32(hexData, offset);
        return Utils::hexToBytes(bytes32.substr(0, length * 2));
    } else {
        // Dynamic bytes
        // First read the length
        std::string lengthHex = readBytes32(hexData, offset);
        size_t dataLength = std::stoull(lengthHex, nullptr, 16);
        
        // Then read the actual data
        std::vector<uint8_t> result;
        size_t hexChars = dataLength * 2;
        size_t chunks = (hexChars + 63) / 64; // Round up to nearest 32-byte chunk
        
        for (size_t i = 0; i < chunks; i++) {
            std::string chunk = readBytes32(hexData, offset);
            size_t charsToRead = std::min(hexChars - i * 64, size_t(64));
            // one temporary: begin() and end() of two different temporaries was undefined behaviour
            auto bytes = Utils::hexToBytes(chunk.substr(0, charsToRead));
            result.insert(result.end(), bytes.begin(), bytes.end());
        }
        
        return result;
    }
}

std::string TypeDecoder::decodeString(const std::string& hexData, size_t& offset) {
    // First read the length
    std::string lengthHex = readBytes32(hexData, offset);
    size_t stringLength = std::stoull(lengthHex, nullptr, 16);
    
    // Then read the actual string data
    std::string result;
    size_t hexChars = stringLength * 2;
    size_t chunks = (hexChars + 63) / 64; // Round up to nearest 32-byte chunk
    
    for (size_t i = 0; i < chunks; i++) {
        std::string chunk = readBytes32(hexData, offset);
        size_t charsToRead = std::min(hexChars - i * 64, size_t(64));
        auto bytes = Utils::hexToBytes(chunk.substr(0, charsToRead));
        result.append(bytes.begin(), bytes.end());
    }
    
    return result;
}

std::vector<DecodedValue> TypeDecoder::decodeArray(const std::string& elementType, 
                                                   const std::string& hexData, 
                                                   size_t& offset, 
                                                   size_t length) {
    std::vector<DecodedValue> result;
    
    if (length == 0) {
        // Dynamic array - read length first
        std::string lengthHex = readBytes32(hexData, offset);
        if (lengthHex.find_first_not_of('0') < 48) {
            throw std::runtime_error("Array length out of range");
        }
        length = std::stoull(lengthHex, nullptr, 16);
    }
    // every element takes at least one 32-byte word: a larger length cannot be valid (and must not drive the loop)
    if (offset > hexData.size() || length > (hexData.size() - offset) / 64) {
        throw std::runtime_error("Array length exceeds the data");
    }
    
    if (isDynamicType(elementType)) {
        // Array of dynamic types - read offsets first
        std::vector<size_t> elementOffsets;
        size_t baseOffset = offset;
        
        for (size_t i = 0; i < length; i++) {
            std::string offsetHex = readBytes32(hexData, offset);
            if (offsetHex.find_first_not_of('0') < 48) {
                throw std::runtime_error("Array element offset out of range");
            }
            size_t elementOffset = baseOffset + std::stoull(offsetHex, nullptr, 16) * 2;
            // standard encoders write elements in order; requiring strictly increasing offsets stops many
            // elements from pointing at the same large payload (quadratic work on hostile data)
            if (!elementOffsets.empty() && elementOffset <= elementOffsets.back()) {
                throw std::runtime_error("Array element offsets are not increasing");
            }
            elementOffsets.push_back(elementOffset);
        }
        
        // Then decode each element at its offset
        for (size_t elementOffset : elementOffsets) {
            result.push_back(decodeValue(elementType, hexData, elementOffset));
        }
    } else {
        // Array of static types - decode sequentially
        for (size_t i = 0; i < length; i++) {
            result.push_back(decodeValue(elementType, hexData, offset));
        }
    }
    
    return result;
}

std::string TypeDecoder::readBytes32(const std::string& hexData, size_t& offset) {
    if (offset + 64 > hexData.length()) {
        throw std::runtime_error("Insufficient data to read 32 bytes");
    }
    if (g_budgetActive) {
        if (g_wordBudget == 0) {
            throw std::runtime_error("Decoding reads more data than the payload holds (overlapping or repeated offsets)");
        }
        --g_wordBudget;
    }
    
    std::string bytes32 = hexData.substr(offset, 64);
    offset += 64;
    return bytes32;
}

uint64_t TypeDecoder::hexToUint64(const std::string& hex) {
    return std::stoull(hex, nullptr, 16);
}

std::string TypeDecoder::removeHexPrefix(const std::string& hex) {
    return Utils::removeHexPrefix(hex);
}

namespace {
bool isTupleType(const std::string& t) {
    return t.size() >= 2 && t.front() == '(' && t.back() == ')';
}

// "(a,b,(c,d)[])" -> {"a", "b", "(c,d)[]"}
std::vector<std::string> tupleComponents(const std::string& t) {
    std::vector<std::string> out;
    int depth = 0;
    size_t start = 1;
    for (size_t i = 1; i + 1 < t.size(); ++i) {
        char c = t[i];
        if (c == '(' || c == '[') ++depth;
        else if (c == ')' || c == ']') --depth;
        else if (c == ',' && depth == 0) {
            out.push_back(t.substr(start, i - start));
            start = i + 1;
        }
    }
    if (t.size() > 2) out.push_back(t.substr(start, t.size() - 1 - start));
    return out;
}

// every visited tuple component / array element costs one word of the read budget, so the work stays
// bounded by the payload even for elements that read nothing themselves
void chargeElement() {
    if (g_budgetActive) {
        if (g_wordBudget == 0) {
            throw std::runtime_error("Decoding visits more elements than the payload holds");
        }
        --g_wordBudget;
    }
}

size_t readOffset(const std::string& word) {
    if (word.find_first_not_of('0') < 48) {
        throw std::runtime_error("Offset or length out of range");
    }
    return std::stoull(word, nullptr, 16);
}
}  // namespace

bool TypeDecoder::isDynamicType(const std::string& type) {
    // bytes, string, T[], T[k] with a dynamic T, and tuples with a dynamic component
    if (type == "bytes" || type == "string") {
        return true;
    }
    if (!type.empty() && type.back() == ']') {
        auto [element, length] = parseArrayType(type);
        if (element.empty()) return false;
        if (type.size() >= 2 && type[type.size() - 2] == '[') return true;  // T[]
        return isDynamicType(element);
    }
    if (isTupleType(type)) {
        for (const auto& c : tupleComponents(type)) {
            if (isDynamicType(c)) return true;
        }
    }
    return false;
}

bool TypeDecoder::needsJsonDecoding(const std::string& type) {
    if (isTupleType(type)) return true;
    if (type.empty() || type.back() != ']') return false;
    auto [element, length] = parseArrayType(type);
    return !element.empty() && (element.back() == ']' || element.back() == ')');
}

size_t TypeDecoder::headWords(const std::string& type) {
    // words a value takes in the head of its enclosing tuple: one (an offset) for dynamic types
    if (isDynamicType(type)) return 1;
    if (isTupleType(type)) {
        size_t n = 0;
        for (const auto& c : tupleComponents(type)) n += headWords(c);
        return n;
    }
    if (!type.empty() && type.back() == ']') {
        auto [element, length] = parseArrayType(type);
        const size_t w = headWords(element);
        if (w != 0 && length > (size_t(1) << 40) / w) {
            throw std::runtime_error("Fixed array type too large: " + type);
        }
        return length * w;
    }
    return 1;
}

void TypeDecoder::appendJsonSequence(const std::vector<std::string>* types, const std::string* repeated, size_t count,
                                     const std::string& hexData, size_t base, std::string& out, int depth) {
    // ABI encoding of (t1, ..., tn) starting at base: heads in order, dynamic heads are offsets from base
    out += '[';
    size_t head = base;
    for (size_t i = 0; i < count; ++i) {
        const std::string& t = types ? (*types)[i] : *repeated;
        chargeElement();
        if (i) out += ',';
        if (isDynamicType(t)) {
            size_t p = head;
            size_t rel = readOffset(readBytes32(hexData, p));
            if (rel > hexData.size() / 2) {
                throw std::runtime_error("Offset exceeds the data");
            }
            appendJsonAt(t, hexData, base + rel * 2, out, depth + 1);
            head += 64;
        } else {
            appendJsonAt(t, hexData, head, out, depth + 1);
            head += 64 * headWords(t);
        }
    }
    out += ']';
}

void TypeDecoder::appendJsonAt(const std::string& type, const std::string& hexData, size_t pos, std::string& out, int depth) {
    static const char* HEX = "0123456789abcdef";
    if (depth > 32) {
        throw std::runtime_error("Type nesting too deep: " + type);
    }
    if (pos > hexData.size()) {
        throw std::runtime_error("Insufficient data");
    }
    if (isTupleType(type)) {
        const auto components = tupleComponents(type);
        if (components.empty()) {
            throw std::runtime_error("Empty tuple type");  // not valid Solidity; zero-width elements
        }
        appendJsonSequence(&components, nullptr, components.size(), hexData, pos, out, depth);
        return;
    }
    if (!type.empty() && type.back() == ']') {
        auto [element, length] = parseArrayType(type);
        if (element.empty()) {
            throw std::runtime_error("Unsupported type: " + type);
        }
        size_t base = pos;
        const bool dynamicLength = type[type.size() - 2] == '[';
        if (dynamicLength) {  // T[]: length word, then the elements
            length = readOffset(readBytes32(hexData, base));
        } else if (length == 0) {
            throw std::runtime_error("Zero-length fixed array type: " + type);
        }
        // every element takes at least one head word (static elements headWords(element) words)
        const size_t remaining = (hexData.size() - std::min(base, hexData.size())) / 64;
        const size_t width = isDynamicType(element) ? 1 : headWords(element);
        if (width == 0 || length > remaining / width) {
            throw std::runtime_error("Array length exceeds the data");
        }
        appendJsonSequence(nullptr, &element, length, hexData, base, out, depth);
        return;
    }
    size_t p = pos;
    if (type == "address") {
        JsonDecoder::appendJsonString(out, decodeAddress(hexData, p));
    } else if (type.compare(0, 4, "uint") == 0) {
        JsonDecoder::appendJsonInteger(out, decodeUint256(hexData, p));
    } else if (type.compare(0, 3, "int") == 0) {
        JsonDecoder::appendJsonInteger(out, decodeInt256(hexData, p));
    } else if (type == "bool") {
        out += decodeBool(hexData, p) ? "true" : "false";
    } else if (type == "string") {
        JsonDecoder::appendJsonString(out, decodeString(hexData, p));
    } else if (type == "bytes" || fixedBytesLength(type)) {
        auto bytes = decodeBytes(hexData, p, type == "bytes" ? 0 : fixedBytesLength(type));
        out += "\"0x";
        for (uint8_t x : bytes) {
            out += HEX[x >> 4];
            out += HEX[x & 15];
        }
        out += '"';
    } else {
        throw std::runtime_error("Unsupported type: " + type);
    }
}

std::pair<std::string, size_t> TypeDecoder::parseArrayType(const std::string& type) {
    // "<element>[<n>]" or "<element>[]" (outermost dimension), else {"", 0}
    if (type.size() < 3 || type.back() != ']') return {"", 0};
    size_t open = type.rfind('[');
    if (open == std::string::npos || open == 0) return {"", 0};
    size_t length = 0;
    for (size_t i = open + 1; i + 1 < type.size(); ++i) {
        if (type[i] < '0' || type[i] > '9') return {"", 0};
        length = length * 10 + static_cast<size_t>(type[i] - '0');
    }
    return {type.substr(0, open), length};
}

} // namespace ethereum_decoder
