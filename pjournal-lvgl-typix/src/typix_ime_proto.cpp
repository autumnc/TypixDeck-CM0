#include "typix_ime_proto.h"

namespace typix_ime_ipc {

const char *op_name(uint8_t op) {
    switch(op) {
    case kOpHello: return "HELLO";
    case kOpKey: return "KEY";
    case kOpSetActive: return "SET_ACTIVE";
    case kOpToggle: return "TOGGLE";
    case kOpToggleFullwidth: return "TOGGLE_FW";
    case kOpToggleTrad: return "TOGGLE_TRAD";
    case kOpToggleEnglish: return "TOGGLE_EN";
    case kOpSwitchSchema: return "SWITCH_SCHEMA";
    case kOpPageUp: return "PAGE_UP";
    case kOpPageDown: return "PAGE_DOWN";
    case kOpGetState: return "GET_STATE";
    case kOpBye: return "BYE";
    case kOpState: return "STATE";
    case kOpPush: return "PUSH";
    default: return "?";
    }
}

bool op_known(uint8_t op) {
    switch(op) {
    case kOpHello:
    case kOpKey:
    case kOpSetActive:
    case kOpToggle:
    case kOpToggleFullwidth:
    case kOpToggleTrad:
    case kOpToggleEnglish:
    case kOpSwitchSchema:
    case kOpPageUp:
    case kOpPageDown:
    case kOpGetState:
    case kOpBye:
    case kOpState:
    case kOpPush:
        return true;
    default:
        return false;
    }
}

long decode(const char *buf, size_t len, Frame &frame) {
    if(len < 5) return 0;
    if(!op_known((uint8_t)buf[0])) return -1;
    return typix_frame::decode_frame(buf, len, frame);
}

Frame state_frame(const ImeState &s, uint8_t op) {
    Frame f;
    f.op = op;
    f.fields.reserve(kStateFixedFields + s.candidates.size());
    f.fields.push_back(bool_text(s.consumed));
    f.fields.push_back(s.commit);
    f.fields.push_back(bool_text(s.connected));
    f.fields.push_back(bool_text(s.active));
    f.fields.push_back(bool_text(s.fullwidth));
    f.fields.push_back(bool_text(s.trad));
    f.fields.push_back(bool_text(s.english));
    f.fields.push_back(to_text(s.highlight));
    f.fields.push_back(to_text(s.page));
    f.fields.push_back(bool_text(s.has_next));
    f.fields.push_back(s.schema);
    f.fields.push_back(s.preedit);
    for(const std::string &c : s.candidates) f.fields.push_back(c);
    return f;
}

bool frame_state(const Frame &f, ImeState &out) {
    if(f.op != kOpState && f.op != kOpPush) return false;
    if(f.fields.size() < kStateFixedFields) return false;
    out.consumed = text_to_bool(f.fields[0]);
    out.commit = f.fields[1];
    out.connected = text_to_bool(f.fields[2]);
    out.active = text_to_bool(f.fields[3]);
    out.fullwidth = text_to_bool(f.fields[4]);
    out.trad = text_to_bool(f.fields[5]);
    out.english = text_to_bool(f.fields[6]);
    out.highlight = (int)text_to_long(f.fields[7], -1);
    out.page = (int)text_to_long(f.fields[8], 1);
    out.has_next = text_to_bool(f.fields[9]);
    out.schema = f.fields[10];
    out.preedit = f.fields[11];
    out.candidates.assign(f.fields.begin() + kStateFixedFields, f.fields.end());
    return true;
}

}  // namespace typix_ime_ipc
