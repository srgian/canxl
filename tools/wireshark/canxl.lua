-- Wireshark / tshark / termshark dissector for the QNX CAN XL stack.
--
--  * "CXL2" virtual CAN bus (UDP 29536): host <-> QNX dev-canxl vcan-udp driver,
--    CAN CC/FD/XL frames in the canxl wire format (docs/FORMATS.md)
--
-- usage:  tshark -X lua_script:tools/wireshark/canxl.lua -r canxl.pcap
--         (host/canxl-tools capture does this for you)

local CXL_PORT = 29536

local types = { [0] = "CC", [1] = "FD", [2] = "XL" }
-- CiA 611-1 SDU types (same table as Wireshark's built-in canxl.sdu_type)
local sdts = { [0x01] = "Content-based Addressing", [0x03] = "CAN CC/CAN FD", [0x04] = "IEEE 802.3 (MAC frame)",
               [0x05] = "IEEE 802.3 (MAC frame) extended", [0x06] = "CAN CC", [0x07] = "CAN FD",
               [0x08] = "CiA 611-2 (Multi-PDU)", [0x09] = "AUTOSAR Multi-PDU", [0x0A] = "CiA 613-2 (CANsec KAP)" }

local p_frame = Proto("cxlwire", "CAN CC/FD/XL frame (canxl project wire format)")
local f = p_frame.fields
f.type  = ProtoField.uint8("cxlwire.type", "Type", base.DEC, types)
f.flags = ProtoField.uint8("cxlwire.flags", "Flags", base.HEX)
f.eff   = ProtoField.bool("cxlwire.flags.eff", "Extended id", 8, nil, 0x01)
f.rtr   = ProtoField.bool("cxlwire.flags.rtr", "RTR", 8, nil, 0x02)
f.brs   = ProtoField.bool("cxlwire.flags.brs", "BRS", 8, nil, 0x04)
f.esi   = ProtoField.bool("cxlwire.flags.esi", "ESI", 8, nil, 0x08)
f.sec   = ProtoField.bool("cxlwire.flags.sec", "XL SEC", 8, nil, 0x10)
f.len   = ProtoField.uint32("cxlwire.len", "Length", base.DEC)
f.id    = ProtoField.uint32("cxlwire.id", "Identifier / priority", base.HEX)
f.sdt   = ProtoField.uint8("cxlwire.sdt", "XL SDU type", base.HEX, sdts)
f.vcid  = ProtoField.uint8("cxlwire.vcid", "XL VCID", base.DEC)
f.af    = ProtoField.uint32("cxlwire.af", "XL acceptance field", base.HEX)
f.ts    = ProtoField.uint64("cxlwire.ts_ns", "Timestamp (ns)", base.DEC)
f.data  = ProtoField.bytes("cxlwire.data", "Data")

local function dissect_frame(tvb, pinfo, tree, prefix)
    if tvb:len() < 24 then return 0 end
    -- wire format v2: type flags sdt vcid | id | af | ts_ns(8) | len(4) | data
    local t = tvb(0, 1):uint()
    local len = tvb(20, 4):uint()
    local id = tvb(4, 4):uint()
    local sub = tree:add(p_frame, tvb(0, math.min(tvb:len(), 24 + len)))
    sub:add(f.type, tvb(0, 1))
    local fl = sub:add(f.flags, tvb(1, 1))
    fl:add(f.eff, tvb(1, 1)); fl:add(f.rtr, tvb(1, 1)); fl:add(f.brs, tvb(1, 1))
    fl:add(f.esi, tvb(1, 1)); fl:add(f.sec, tvb(1, 1))
    sub:add(f.id, tvb(4, 4))
    if t == 2 then
        sub:add(f.sdt, tvb(2, 1)); sub:add(f.vcid, tvb(3, 1)); sub:add(f.af, tvb(8, 4))
    end
    sub:add(f.ts, tvb(12, 8))
    sub:add(f.len, tvb(20, 4))
    if len > 0 and tvb:len() >= 24 + len then sub:add(f.data, tvb(24, len)) end
    local desc
    if t == 2 then
        desc = string.format("%s XL prio=0x%03X len=%d sdt=0x%02X vcid=%d", prefix, id, len, tvb(2, 1):uint(),
                             tvb(3, 1):uint())
    else
        desc = string.format("%s %s id=0x%X len=%d", prefix, types[t] or "?", id, len)
    end
    sub:append_text(": " .. desc)
    return 24 + len, desc
end

-- virtual CAN bus ---------------------------------------------------------
local p_vbus = Proto("cxlvbus", "canxl virtual CAN bus")
local vf = p_vbus.fields
vf.magic = ProtoField.string("cxlvbus.magic", "Magic")

function p_vbus.dissector(tvb, pinfo, tree)
    if tvb:len() < 4 or tvb(0, 4):string() ~= "CXL2" then return 0 end
    pinfo.cols.protocol = "CANXL-VBUS"
    local sub = tree:add(p_vbus, tvb())
    sub:add(vf.magic, tvb(0, 4))
    if tvb:len() == 4 then
        pinfo.cols.info = "keepalive"
        return 4
    end
    local _, desc = dissect_frame(tvb(4):tvb(), pinfo, sub, "bus")
    pinfo.cols.info = desc or "frame"
    return tvb:len()
end
DissectorTable.get("udp.port"):add(CXL_PORT, p_vbus)
