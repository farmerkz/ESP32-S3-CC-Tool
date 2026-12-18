/*
 * ESP32-CC-Tool - Web-based debugger/programmer for CC253x/CC254x
 * Copyright (C) 2026 <your name or handle>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */

// --- GLOBALS ---
  let curLang = 'en';
  let debugTimer = null;
  let currentAction = '';
  let espPins = { clk: '?', data: '?', rst: '?' };
  let translations = {};
  let lastLogMsg = ""; 
  let viewMode = 'asm'; // or 'hex'
  let defaultWifiSsid = "";


  const targets = {
    'std': { name: 'Standard', map: { data: 'P2.1 (Data)', clk: 'P2.2 (Clock)', rst: 'RESET_N', gnd: 'GND', vcc: 'VDD' } },
    'e18': { name: 'E18-MS1', map: { data: 'Pin 4 (P2.1)', clk: 'Pin 3 (P2.2)', rst: 'Pin 24 (RESET)', gnd: 'Pin 1 (GND)', vcc: 'Pin 2 (VDD)' } },
    'jdy08': { name: 'JDY-08', map: { data: 'Pin 3 (P2.1)', clk: 'Pin 2 (P2.2)', rst: 'Pin 23 (RESET)', gnd: 'Pin 24 (GND)', vcc: 'Pin 1 (VDD)' } },
  };

  window.onload = function() {
      let saved = localStorage.getItem('cc_lang');
      if(saved) curLang = saved;
      else {
          let navLang = navigator.language.substring(0,2);
          if(['de','en','es','fr','it','pl','cs','ja','zh','uk','ru'].includes(navLang)) curLang = navLang;
      }
      let langSel = document.getElementById('langSelect');
      if(langSel) langSel.value = curLang;

      fetch('/api/lang').then(r=>r.json()).then(l => {
          translations = l; updateTexts(); 
          fetch('/api/pins').then(r=>r.json()).then(p => { espPins = p; updatePinoutView(); });
          fetch('/api/system_info').then(r=>r.json()).then(info => { log("System IP: " + info.ip); loadWifiInfo(); autoConnect(); });
          loadPinsConfig(); // Pre-fill the Settings tab pin inputs with the saved config
      }).catch(e=>{ log("Init Error: " + e); });
  };

  // --- 8051 DISASSEMBLER ENGINE ---

// Mapping: Opcode -> { len: Long in bytes, mask: Format string }
// $1 = First argument (byte after opcode)
// $2 = Second argument
// rel = Relative jump (calculated)
// bit = Bit address
const OPCODES = {
  0x00: { l:1, t:"NOP" },
  0x01: { l:2, t:"AJMP $1" },
  0x02: { l:3, t:"LJMP $1$2" },
  0x03: { l:1, t:"RR A" },
  0x04: { l:1, t:"INC A" },
  0x05: { l:2, t:"INC $1" },
  0x06: { l:1, t:"INC @R0" },
  0x07: { l:1, t:"INC @R1" },
  0x08: { l:1, t:"INC R0" },
  0x09: { l:1, t:"INC R1" },
  0x0A: { l:1, t:"INC R2" },
  0x0B: { l:1, t:"INC R3" },
  0x0C: { l:1, t:"INC R4" },
  0x0D: { l:1, t:"INC R5" },
  0x0E: { l:1, t:"INC R6" },
  0x0F: { l:1, t:"INC R7" },
  0x10: { l:3, t:"JBC $1, $rel" },
  0x11: { l:2, t:"ACALL $1" },
  0x12: { l:3, t:"LCALL $1$2" },
  0x13: { l:1, t:"RRC A" },
  0x14: { l:1, t:"DEC A" },
  0x15: { l:2, t:"DEC $1" },
  0x16: { l:1, t:"DEC @R0" },
  0x17: { l:1, t:"DEC @R1" },
  0x18: { l:1, t:"DEC R0" },
  0x19: { l:1, t:"DEC R1" },
  0x1A: { l:1, t:"DEC R2" },
  0x1B: { l:1, t:"DEC R3" },
  0x1C: { l:1, t:"DEC R4" },
  0x1D: { l:1, t:"DEC R5" },
  0x1E: { l:1, t:"DEC R6" },
  0x1F: { l:1, t:"DEC R7" },
  0x20: { l:3, t:"JB $1, $rel" },
  0x21: { l:2, t:"AJMP $1" },
  0x22: { l:1, t:"RET" },
  0x23: { l:1, t:"RL A" },
  0x24: { l:2, t:"ADD A, #$1" },
  0x25: { l:2, t:"ADD A, $1" },
  0x26: { l:1, t:"ADD A, @R0" },
  0x27: { l:1, t:"ADD A, @R1" },
  0x28: { l:1, t:"ADD A, R0" },
  0x29: { l:1, t:"ADD A, R1" },
  0x2A: { l:1, t:"ADD A, R2" },
  0x2B: { l:1, t:"ADD A, R3" },
  0x2C: { l:1, t:"ADD A, R4" },
  0x2D: { l:1, t:"ADD A, R5" },
  0x2E: { l:1, t:"ADD A, R6" },
  0x2F: { l:1, t:"ADD A, R7" },
  0x30: { l:3, t:"JNB $1, $rel" },
  0x31: { l:2, t:"ACALL $1" },
  0x32: { l:1, t:"RETI" },
  0x33: { l:1, t:"RLC A" },
  0x34: { l:2, t:"ADDC A, #$1" },
  0x35: { l:2, t:"ADDC A, $1" },
  0x36: { l:1, t:"ADDC A, @R0" },
  0x37: { l:1, t:"ADDC A, @R1" },
  0x38: { l:1, t:"ADDC A, R0" },
  0x39: { l:1, t:"ADDC A, R1" },
  0x3A: { l:1, t:"ADDC A, R2" },
  0x3B: { l:1, t:"ADDC A, R3" },
  0x3C: { l:1, t:"ADDC A, R4" },
  0x3D: { l:1, t:"ADDC A, R5" },
  0x3E: { l:1, t:"ADDC A, R6" },
  0x3F: { l:1, t:"ADDC A, R7" },
  0x40: { l:2, t:"JC $rel" },
  0x41: { l:2, t:"AJMP $1" },
  0x42: { l:2, t:"ORL $1, A" },
  0x43: { l:3, t:"ORL $1, #$2" },
  0x44: { l:2, t:"ORL A, #$1" },
  0x45: { l:2, t:"ORL A, $1" },
  0x46: { l:1, t:"ORL A, @R0" },
  0x47: { l:1, t:"ORL A, @R1" },
  0x48: { l:1, t:"ORL A, R0" },
  0x49: { l:1, t:"ORL A, R1" },
  0x4A: { l:1, t:"ORL A, R2" },
  0x4B: { l:1, t:"ORL A, R3" },
  0x4C: { l:1, t:"ORL A, R4" },
  0x4D: { l:1, t:"ORL A, R5" },
  0x4E: { l:1, t:"ORL A, R6" },
  0x4F: { l:1, t:"ORL A, R7" },
  0x50: { l:2, t:"JNC $rel" },
  0x51: { l:2, t:"ACALL $1" },
  0x52: { l:2, t:"ANL $1, A" },
  0x53: { l:3, t:"ANL $1, #$2" },
  0x54: { l:2, t:"ANL A, #$1" },
  0x55: { l:2, t:"ANL A, $1" },
  0x56: { l:1, t:"ANL A, @R0" },
  0x57: { l:1, t:"ANL A, @R1" },
  0x58: { l:1, t:"ANL A, R0" },
  0x59: { l:1, t:"ANL A, R1" },
  0x5A: { l:1, t:"ANL A, R2" },
  0x5B: { l:1, t:"ANL A, R3" },
  0x5C: { l:1, t:"ANL A, R4" },
  0x5D: { l:1, t:"ANL A, R5" },
  0x5E: { l:1, t:"ANL A, R6" },
  0x5F: { l:1, t:"ANL A, R7" },
  0x60: { l:2, t:"JZ $rel" },
  0x61: { l:2, t:"AJMP $1" },
  0x62: { l:2, t:"XRL $1, A" },
  0x63: { l:3, t:"XRL $1, #$2" },
  0x64: { l:2, t:"XRL A, #$1" },
  0x65: { l:2, t:"XRL A, $1" },
  0x66: { l:1, t:"XRL A, @R0" },
  0x67: { l:1, t:"XRL A, @R1" },
  0x68: { l:1, t:"XRL A, R0" },
  0x69: { l:1, t:"XRL A, R1" },
  0x6A: { l:1, t:"XRL A, R2" },
  0x6B: { l:1, t:"XRL A, R3" },
  0x6C: { l:1, t:"XRL A, R4" },
  0x6D: { l:1, t:"XRL A, R5" },
  0x6E: { l:1, t:"XRL A, R6" },
  0x6F: { l:1, t:"XRL A, R7" },
  0x70: { l:2, t:"JNZ $rel" },
  0x71: { l:2, t:"ACALL $1" },
  0x72: { l:2, t:"ORL C, $1" },
  0x73: { l:1, t:"JMP @A+DPTR" },
  0x74: { l:2, t:"MOV A, #$1" },
  0x75: { l:3, t:"MOV $1, #$2" },
  0x76: { l:2, t:"MOV @R0, #$1" },
  0x77: { l:2, t:"MOV @R1, #$1" },
  0x78: { l:2, t:"MOV R0, #$1" },
  0x79: { l:2, t:"MOV R1, #$1" },
  0x7A: { l:2, t:"MOV R2, #$1" },
  0x7B: { l:2, t:"MOV R3, #$1" },
  0x7C: { l:2, t:"MOV R4, #$1" },
  0x7D: { l:2, t:"MOV R5, #$1" },
  0x7E: { l:2, t:"MOV R6, #$1" },
  0x7F: { l:2, t:"MOV R7, #$1" },
  0x80: { l:2, t:"SJMP $rel" },
  0x81: { l:2, t:"AJMP $1" },
  0x82: { l:2, t:"ANL C, $1" },
  0x83: { l:1, t:"MOVC A, @A+PC" },
  0x84: { l:1, t:"DIV AB" },
  0x85: { l:3, t:"MOV $2, $1" },
  0x86: { l:2, t:"MOV $1, @R0" },
  0x87: { l:2, t:"MOV $1, @R1" },
  0x88: { l:2, t:"MOV $1, R0" },
  0x89: { l:2, t:"MOV $1, R1" },
  0x8A: { l:2, t:"MOV $1, R2" },
  0x8B: { l:2, t:"MOV $1, R3" },
  0x8C: { l:2, t:"MOV $1, R4" },
  0x8D: { l:2, t:"MOV $1, R5" },
  0x8E: { l:2, t:"MOV $1, R6" },
  0x8F: { l:2, t:"MOV $1, R7" },
  0x90: { l:3, t:"MOV DPTR, #$1$2" },
  0x91: { l:2, t:"ACALL $1" },
  0x92: { l:2, t:"MOV $1, C" },
  0x93: { l:1, t:"MOVC A, @A+DPTR" },
  0x94: { l:2, t:"SUBB A, #$1" },
  0x95: { l:2, t:"SUBB A, $1" },
  0x96: { l:1, t:"SUBB A, @R0" },
  0x97: { l:1, t:"SUBB A, @R1" },
  0x98: { l:1, t:"SUBB A, R0" },
  0x99: { l:1, t:"SUBB A, R1" },
  0x9A: { l:1, t:"SUBB A, R2" },
  0x9B: { l:1, t:"SUBB A, R3" },
  0x9C: { l:1, t:"SUBB A, R4" },
  0x9D: { l:1, t:"SUBB A, R5" },
  0x9E: { l:1, t:"SUBB A, R6" },
  0x9F: { l:1, t:"SUBB A, R7" },
  0xA0: { l:2, t:"ORL C, /$1" },
  0xA1: { l:2, t:"AJMP $1" },
  0xA2: { l:2, t:"MOV C, $1" },
  0xA3: { l:1, t:"INC DPTR" },
  0xA4: { l:1, t:"MUL AB" },
  0xA5: { l:1, t:"DB 0xA5" }, // Reserved
  0xA6: { l:2, t:"MOV @R0, $1" },
  0xA7: { l:2, t:"MOV @R1, $1" },
  0xA8: { l:2, t:"MOV R0, $1" },
  0xA9: { l:2, t:"MOV R1, $1" },
  0xAA: { l:2, t:"MOV R2, $1" },
  0xAB: { l:2, t:"MOV R3, $1" },
  0xAC: { l:2, t:"MOV R4, $1" },
  0xAD: { l:2, t:"MOV R5, $1" },
  0xAE: { l:2, t:"MOV R6, $1" },
  0xAF: { l:2, t:"MOV R7, $1" },
  0xB0: { l:2, t:"ANL C, /$1" },
  0xB1: { l:2, t:"ACALL $1" },
  0xB2: { l:2, t:"CPL $1" },
  0xB3: { l:1, t:"CPL C" },
  0xB4: { l:3, t:"CJNE A, #$1, $rel" },
  0xB5: { l:3, t:"CJNE A, $1, $rel" },
  0xB6: { l:3, t:"CJNE @R0, #$1, $rel" },
  0xB7: { l:3, t:"CJNE @R1, #$1, $rel" },
  0xB8: { l:3, t:"CJNE R0, #$1, $rel" },
  0xB9: { l:3, t:"CJNE R1, #$1, $rel" },
  0xBA: { l:3, t:"CJNE R2, #$1, $rel" },
  0xBB: { l:3, t:"CJNE R3, #$1, $rel" },
  0xBC: { l:3, t:"CJNE R4, #$1, $rel" },
  0xBD: { l:3, t:"CJNE R5, #$1, $rel" },
  0xBE: { l:3, t:"CJNE R6, #$1, $rel" },
  0xBF: { l:3, t:"CJNE R7, #$1, $rel" },
  0xC0: { l:2, t:"PUSH $1" },
  0xC1: { l:2, t:"AJMP $1" },
  0xC2: { l:2, t:"CLR $1" },
  0xC3: { l:1, t:"CLR C" },
  0xC4: { l:1, t:"SWAP A" },
  0xC5: { l:2, t:"XCH A, $1" },
  0xC6: { l:1, t:"XCH A, @R0" },
  0xC7: { l:1, t:"XCH A, @R1" },
  0xC8: { l:1, t:"XCH A, R0" },
  0xC9: { l:1, t:"XCH A, R1" },
  0xCA: { l:1, t:"XCH A, R2" },
  0xCB: { l:1, t:"XCH A, R3" },
  0xCC: { l:1, t:"XCH A, R4" },
  0xCD: { l:1, t:"XCH A, R5" },
  0xCE: { l:1, t:"XCH A, R6" },
  0xCF: { l:1, t:"XCH A, R7" },
  0xD0: { l:2, t:"POP $1" },
  0xD1: { l:2, t:"ACALL $1" },
  0xD2: { l:2, t:"SETB $1" },
  0xD3: { l:1, t:"SETB C" },
  0xD4: { l:1, t:"DA A" },
  0xD5: { l:3, t:"DJNZ $1, $rel" },
  0xD6: { l:1, t:"XCHD A, @R0" },
  0xD7: { l:1, t:"XCHD A, @R1" },
  0xD8: { l:2, t:"DJNZ R0, $rel" },
  0xD9: { l:2, t:"DJNZ R1, $rel" },
  0xDA: { l:2, t:"DJNZ R2, $rel" },
  0xDB: { l:2, t:"DJNZ R3, $rel" },
  0xDC: { l:2, t:"DJNZ R4, $rel" },
  0xDD: { l:2, t:"DJNZ R5, $rel" },
  0xDE: { l:2, t:"DJNZ R6, $rel" },
  0xDF: { l:2, t:"DJNZ R7, $rel" },
  0xE0: { l:1, t:"MOVX A, @DPTR" },
  0xE1: { l:2, t:"AJMP $1" },
  0xE2: { l:1, t:"MOVX A, @R0" },
  0xE3: { l:1, t:"MOVX A, @R1" },
  0xE4: { l:1, t:"CLR A" },
  0xE5: { l:2, t:"MOV A, $1" },
  0xE6: { l:1, t:"MOV A, @R0" },
  0xE7: { l:1, t:"MOV A, @R1" },
  0xE8: { l:1, t:"MOV A, R0" },
  0xE9: { l:1, t:"MOV A, R1" },
  0xEA: { l:1, t:"MOV A, R2" },
  0xEB: { l:1, t:"MOV A, R3" },
  0xEC: { l:1, t:"MOV A, R4" },
  0xED: { l:1, t:"MOV A, R5" },
  0xEE: { l:1, t:"MOV A, R6" },
  0xEF: { l:1, t:"MOV A, R7" },
  0xF0: { l:1, t:"MOVX @DPTR, A" },
  0xF1: { l:2, t:"ACALL $1" },
  0xF2: { l:1, t:"MOVX @R0, A" },
  0xF3: { l:1, t:"MOVX @R1, A" },
  0xF4: { l:1, t:"CPL A" },
  0xF5: { l:2, t:"MOV $1, A" },
  0xF6: { l:1, t:"MOV @R0, A" },
  0xF7: { l:1, t:"MOV @R1, A" },
  0xF8: { l:1, t:"MOV R0, A" },
  0xF9: { l:1, t:"MOV R1, A" },
  0xFA: { l:1, t:"MOV R2, A" },
  0xFB: { l:1, t:"MOV R3, A" },
  0xFC: { l:1, t:"MOV R4, A" },
  0xFD: { l:1, t:"MOV R5, A" },
  0xFE: { l:1, t:"MOV R6, A" },
  0xFF: { l:1, t:"MOV R7, A" }
};

function disassembleBlock(startAddr, bytes) {
    let output = [];
    let i = 0;
    
    while(i < bytes.length) {
        let addr = startAddr + i;
        let op = bytes[i];
        let def = OPCODES[op];
        
        let hexStr = "";
        let mnemonic = "";
        let len = 1;

        if (def) {
            len = def.l;
            // Make sure we have enough bytes left in the buffer
            if (i + len > bytes.length) {
                mnemonic = "??? (incomplete)";
                hexStr = bytes.slice(i).map(b=>b.toString(16).padStart(2,'0')).join(" ");
                i = bytes.length; // Stop here
            } else {
                // Extract the arguments
                let arg1 = (len > 1) ? bytes[i+1] : 0;
                let arg2 = (len > 2) ? bytes[i+2] : 0;
                
                // Build the hex string for display
                for(let k=0; k<len; k++) hexStr += bytes[i+k].toString(16).toUpperCase().padStart(2,'0') + " ";
                
                // Format the mnemonic
                mnemonic = def.t;
                
                // Substitutions
                mnemonic = mnemonic.replace("$1", arg1.toString(16).toUpperCase().padStart(2,'0'));
                mnemonic = mnemonic.replace("$2", arg2.toString(16).toUpperCase().padStart(2,'0'));
                
                // Compute relative jumps (SJMP, DJNZ, etc.)
                if (mnemonic.includes("$rel")) {
                    // The argument is a signed byte offset
                    let offset = arg1;
                    if (offset > 127) offset -= 256;
                    // Target = current instruction address + instruction length + offset
                    let dest = addr + len + offset; 
                    mnemonic = mnemonic.replace("$rel", "0x" + dest.toString(16).toUpperCase().padStart(4,'0'));
                }
            }
        } else {
            // Unknown opcode -> just show it as DB (Define Byte)
            hexStr = op.toString(16).toUpperCase().padStart(2,'0');
            mnemonic = `DB 0x${hexStr.trim()}`;
        }

        output.push({
            addr: addr,
            addrStr: "0x" + addr.toString(16).toUpperCase().padStart(4,'0'),
            hex: hexStr,
            asm: mnemonic,
            rawLen: len
        });
        
        i += len;
    }
    return output;
  }

  function switchTab(id) {
      document.querySelectorAll('.tab').forEach(el => el.classList.remove('active'));
      document.querySelectorAll('.content-area').forEach(el => el.classList.remove('active'));
      let btn = document.querySelector(`.tab[onclick="switchTab('${id}')"]`);
      if(btn) btn.classList.add('active');
      let content = document.getElementById(id);
      if(content) content.classList.add('active');
      if(id === 'debugger') startDebugPoll(); else stopDebugPoll();
  }

  // --- UI HELPER ---
  function t(key) { return (translations[curLang] && translations[curLang][key]) ? translations[curLang][key] : key; }
  function changeLang(val) { curLang = val; localStorage.setItem('cc_lang', val); updateTexts(); updatePinoutView(); updateDefaultWifiView(); }
  function updateTexts() { document.querySelectorAll('[data-i18n]').forEach(el => { el.innerText = t(el.dataset.i18n); }); }

  function updatePinoutView() {
      const sel = document.getElementById('targetSelect'); if(!sel) return;
      const tg = targets[sel.value];
      let html = `<div class="pin-row header"><span>ESP32</span><span>TARGET</span></div>`;
      const row = (l,p,t) => `<div class="pin-row"><span class="esp-pin">GPIO ${p} (${l})</span><span class="target-pin">${t}</span></div>`;
      html += row('Data',espPins.data,tg.map.data) + row('Clock',espPins.clk,tg.map.clk) + row('Reset',espPins.rst,tg.map.rst);
      html += row('GND','GND',tg.map.gnd) + row('3.3V','3.3V',tg.map.vcc);
      document.getElementById('pinoutContainer').innerHTML = html;
  }

  // --- LOGGING SYSTEM (DOM BASED) ---
  function log(msg) {
      const now = new Date();
      const timeSimple = now.toLocaleTimeString(); 
      const timeDetail = timeSimple + "." + String(now.getMilliseconds()).padStart(3, '0');

      // Helper to append a line
      const appendLine = (parentId, text, isBusyUpdate) => {
          const el = document.getElementById(parentId);
          if(!el) return;

          // Check if the last line was a "BUSY" update
          const lastDiv = el.lastElementChild;
          
          if (isBusyUpdate && lastDiv && lastDiv.innerText.includes("BUSY")) {
              lastDiv.innerText = text;
          } 
          else {
              const div = document.createElement('div');
              div.innerText = text;
              div.style.borderBottom = "1px solid #111"; 
              div.style.padding = "2px 0";
              el.appendChild(div);
          }
          
          // Autoscroll
          el.scrollTop = el.scrollHeight;
      };

      // 1. Small Log (Flasher Tab) - FIX: Hide Debug Info
      // We only show the message here if it does NOT start with "DBG:"
      if (!msg.startsWith("DBG:")) {
          appendLine('log', `[${timeSimple}] ${msg}`, msg.includes("BUSY"));
      }

      // 2. Large Log (Console Tab) - Here we show EVERYTHING
      appendLine('log_mirror', `[${timeDetail}] ${msg}`, false); 
  }
  
  function clearLog(target) { 
      const clearEl = (id) => {
          let el = document.getElementById(id);
          if(el) el.innerHTML = ""; // Delete all content
      };

      if (target === 'log') {
          clearEl('log');
          log("--- Cleared ---"); // Small note
      } else {
          clearEl('log');
          clearEl('log_mirror');
          lastLogMsg = ""; 
          // Insert a small note into the large log
          let el = document.getElementById('log_mirror');
          if(el) {
               let div = document.createElement('div');
               div.innerText = "Log cleared.";
               el.appendChild(div);
          }
      }
  }

  function downloadLog() {
      const el = document.getElementById('log_mirror');
      if(!el) return;
      
      // innerText automatically retrieves the line breaks of the divs.
      const logContent = el.innerText;
      const blob = new Blob([logContent], { type: 'text/plain' });
      const url = window.URL.createObjectURL(blob);
      const a = document.createElement('a');
      
      const timestamp = new Date().toISOString().replace(/[:.]/g, '-');
      a.href = url;
      a.download = `cc_flasher_log_${timestamp}.txt`;
      document.body.appendChild(a);
      a.click();
      
      window.URL.revokeObjectURL(url);
      document.body.removeChild(a);
  }
  
  function toggleAllButtons(disabled) { 
      // Buttons in the Flasher tab
      document.querySelectorAll('#flasher button').forEach(btn => btn.disabled = disabled); 
      // Lock the tabs
      document.querySelectorAll('.tab').forEach(tab => {
          if(disabled) tab.classList.add('disabled'); else tab.classList.remove('disabled');
      });
  }

  function cmd(action) { toggleAllButtons(true); log("CMD: " + action); fetch('/api/' + action).then(r=>r.text()).then(txt=>{ log("RES: " + txt); toggleAllButtons(false); }).catch(e=>{ log("Err: "+e); toggleAllButtons(false); }); }

  function autoConnect() { fetch('/api/init').then(r=>r.text()).then(txt => { getChipInfo(); }).catch(e => log("Auto-Connect: No response.")); }

  function saveWifi() {
    const ssid = document.getElementById('wifiSsid').value.trim();
    const pass = document.getElementById('wifiPass').value;
    if(!ssid) { log("WiFi: SSID cannot be empty."); return; }
    const body = new URLSearchParams({ ssid, pass });
    fetch('/api/save_wifi', { method: 'POST', body }).then(r=>r.text()).then(t=>{ log("WiFi: " + t); }).catch(e=>log("WiFi Err: "+e));
  }

  function updateDefaultWifiView() {
    const defEl = document.getElementById('wifiDefaultSsid');
    if (!defEl) return;
    defEl.value = (defaultWifiSsid && defaultWifiSsid.length > 0) ? defaultWifiSsid : t('lbl_default_wifi_not_set');
  }

  function loadWifiInfo() {
    fetch('/api/system_info').then(r=>r.json()).then(info => {
      const el = document.getElementById('wifiModeInfo');
      if(el) el.innerText = "Mode: " + info.mode + "  |  IP: " + info.ip;
      defaultWifiSsid = info.default_ssid || "";
      updateDefaultWifiView();
      const authUserEl = document.getElementById('authUser');
      if (authUserEl && info.auth_user !== undefined) {
        authUserEl.value = info.auth_user;
      }
      const otaInfoEl = document.getElementById('otaVersionInfo');
      if (otaInfoEl) {
        otaInfoEl.innerText = "Version: " + (info.app_version || "—") + "  |  Slot: " + (info.ota_partition || "—");
      }
    }).catch(()=>{});
  }

  function saveAuth() {
    const user = document.getElementById('authUser').value.trim();
    const pass = document.getElementById('authPass').value;
    const confirmPass = document.getElementById('authPassConfirm').value;
    const statusEl = document.getElementById('authStatusInfo');

    const showAuthStatus = (msg, color) => {
      if (statusEl) {
        statusEl.innerText = msg;
        statusEl.style.color = color;
      }
    };

    if (!user) {
      const msg = t('err_auth_user_empty');
      showAuthStatus(msg, 'var(--danger)');
      log("Auth: " + msg);
      return;
    }
    if (user.includes(':')) {
      const msg = t('err_auth_user_colon');
      showAuthStatus(msg, 'var(--danger)');
      log("Auth: " + msg);
      return;
    }
    if (!pass) {
      const msg = t('err_auth_pass_empty');
      showAuthStatus(msg, 'var(--danger)');
      log("Auth: " + msg);
      return;
    }
    if (pass !== confirmPass) {
      const msg = t('err_auth_pass_mismatch');
      showAuthStatus(msg, 'var(--danger)');
      log("Auth: " + msg);
      return;
    }

    const body = new URLSearchParams({ user, pass });
    fetch('/api/save_auth', { method: 'POST', body })
      .then(async r => {
        const text = await r.text();
        if (!r.ok) throw new Error(text || ('HTTP ' + r.status));
        document.getElementById('authPass').value = '';
        document.getElementById('authPassConfirm').value = '';
        showAuthStatus(text, 'var(--success)');
        log("Auth: " + text);
        setTimeout(() => { location.reload(); }, 800);
      })
      .catch(e => {
        showAuthStatus(e.message, 'var(--danger)');
        log("Auth Err: " + e.message);
      });
  }

  function triggerOtaUpload() {
    const input = document.getElementById('otaFileInput');
    if (input) input.click();
  }

  function onOtaFileSelected(input) {
    if (!input.files || !input.files[0]) return;
    const file = input.files[0];
    input.value = '';

    if (!confirm(t('msg_ota_confirm') + "\n\n" + file.name + " (" + file.size + " B)")) {
      return;
    }

    const btn = document.getElementById('btnOtaUpload');
    const progCont = document.getElementById('otaProgCont');
    const progBar = document.getElementById('otaProgBar');
    const statusText = document.getElementById('otaStatusText');

    if (btn) btn.disabled = true;
    if (progCont) progCont.style.display = 'block';
    if (progBar) {
      progBar.style.width = '0%';
      progBar.style.backgroundColor = 'var(--accent)';
    }
    if (statusText) {
      statusText.style.display = 'block';
      statusText.style.color = 'var(--text-muted)';
      statusText.innerText = t('msg_ota_uploading') + " 0%";
    }
    log("OTA: Uploading " + file.name + " (" + file.size + " bytes)...");

    const xhr = new XMLHttpRequest();
    xhr.open("POST", "/api/ota", true);
    xhr.setRequestHeader('Content-Type', 'application/octet-stream');

    xhr.upload.onprogress = function(e) {
      if (e.lengthComputable && e.total > 0) {
        const pct = Math.round((e.loaded / e.total) * 100);
        if (progBar) progBar.style.width = pct + '%';
        if (statusText) statusText.innerText = t('msg_ota_uploading') + " " + pct + "%";
      }
    };

    xhr.onload = function() {
      if (xhr.status === 200) {
        if (progBar) {
          progBar.style.width = '100%';
          progBar.style.backgroundColor = 'var(--success)';
        }
        if (statusText) {
          statusText.style.color = 'var(--success)';
          statusText.innerText = t('msg_ota_rebooting');
        }
        log("OTA: " + xhr.responseText);
        setTimeout(() => { location.reload(); }, 5000);
      } else {
        const err = xhr.responseText || ('HTTP ' + xhr.status);
        if (progBar) progBar.style.backgroundColor = 'var(--danger)';
        if (statusText) {
          statusText.style.color = 'var(--danger)';
          statusText.innerText = err;
        }
        if (btn) btn.disabled = false;
        log("OTA Err: " + err);
      }
    };

    xhr.onerror = function() {
      if (progBar) progBar.style.backgroundColor = 'var(--danger)';
      if (statusText) {
        statusText.style.color = 'var(--danger)';
        statusText.innerText = 'Network error';
      }
      if (btn) btn.disabled = false;
      log("OTA Err: Network error");
    };

    xhr.send(file);
  }

  function savePins() {
    const clk  = parseInt(document.getElementById('pinClk').value, 10);
    const data = parseInt(document.getElementById('pinData').value, 10);
    const rst  = parseInt(document.getElementById('pinRst').value, 10);

    if (isNaN(clk) || isNaN(data) || isNaN(rst)) { log("Pins: all three GPIO numbers are required."); return; }
    if (clk === data || clk === rst || data === rst) { log("Pins: CLK, DATA and RESET must be different GPIOs."); return; }

    const body = new URLSearchParams({ clk, data, rst });
    fetch('/api/save_pins', { method: 'POST', body }).then(r=>r.text()).then(t=>{ log("Pins: " + t); }).catch(e=>log("Pins Err: "+e));

    document.getElementById('pinsStatusInfo').style.display = 'none';
    document.getElementById('RestartingInfo').style.display = 'block';
    
    setTimeout(() => {
        location.reload();
    }, 1000);
 }

 // Loads the currently saved pins when the tab opens (the endpoint already exists)
 function loadPinsConfig() {
    fetch('/api/pins').then(r=>r.json()).then(d => {
        document.getElementById('pinClk').value = d.clk;
        document.getElementById('pinData').value = d.data;
        document.getElementById('pinRst').value = d.rst;
    }).catch(e => log("Pins load err: " + e));
 }

  function getChipInfo() {
    toggleAllButtons(true); 
    document.getElementById('infoTableContainer').innerHTML = "<p style='color:#888'>Reading Chip...</p>";
    document.getElementById('hexPreview').style.display = 'none';
    
    fetch('/api/info').then(r=>r.json()).then(data => {
        let lockCol = data.locked ? "#ff1744" : "#00c853";
        let statusText = data.locked ? "LOCKED" : "Unlocked";
        let badge = document.getElementById('connStatus');
        if(badge) { badge.innerText = statusText; badge.style.background = lockCol; }

        let secMacText = "—";
        if (!data.locked && data.secondary_mac) {
            secMacText = data.secondary_mac_set
                ? `${data.secondary_mac} <span style="color:#00c853; font-size:0.8em;">(${t('lbl_sec_mac_custom')})</span>`
                : `${data.secondary_mac} <span style="color:var(--text-muted); font-size:0.8em;">(${t('lbl_sec_mac_erased')})</span>`;
        } else if (data.locked) {
            secMacText = "LOCKED";
        }

        let html = `<table>
            <tr><th>Status</th><td style="color:${lockCol}"><b>${statusText}</b></td></tr>
            <tr><th>Model</th><td><b>${data.model}</b></td></tr>
            <tr><th>Rev</th><td>${data.rev}</td></tr>
            <tr><th>Flash</th><td>${data.flash}</td></tr>
            <tr><th>SRAM</th><td>${data.sram}</td></tr>
            <tr><th>Primary MAC</th><td>${data.mac}</td></tr>
            <tr><th>Secondary MAC</th><td id="chip-secondary-mac">${secMacText}</td></tr>
            <tr><th>USB</th><td>${data.usb ? "Yes" : "No"}</td></tr>
            </table>`;
        document.getElementById('infoTableContainer').innerHTML = html;
        
        if(data.preview && data.preview !== "LOCKED") {
            let raw = data.preview.trim().split(" ");
            let formatted = "<div style='color:#00e676; margin-bottom:5px;'>Flash Preview:</div>";
            
            for(let i = 0; i < raw.length; i += 8) {
                let bytes = raw.slice(i, i + 8).join(" ");
                
                if ((i / 8) % 2 === 0) {
                    let addr = (i).toString(16).toUpperCase().padStart(4, '0');
                    formatted += `<span class="hex-addr">${addr}:</span>${bytes}\n`;
                } else {
                    formatted += `<span class="hex-addr" style="visibility: hidden;">0000:</span>${bytes}\n`;
                }
            }
            
            let hp = document.getElementById('hexPreview'); 
            hp.innerHTML = formatted; 
            hp.style.display = 'block';
        }        

        toggleAllButtons(false);
        if(data.locked) {
             ['btnFlash','btnVerify','btnDump'].forEach(id => { let b=document.getElementById(id); if(b) b.disabled=true; });
             log("INFO: Chip is LOCKED.");
        }
    }).catch(e=>{ 
        document.getElementById('infoTableContainer').innerHTML = "<p style='color:#ff5252'>No answer.</p>";
        
        // set Header status to OFFLINE
        let badge = document.getElementById('connStatus');
        if(badge) { 
            badge.innerText = "OFFLINE"; 
            badge.style.background = "#555"; // grey/dark
        }
        
        toggleAllButtons(false); 
    });
  }

  function dumpFirmware() {
    log("Starting Dump..."); toggleAllButtons(true);
    document.getElementById('dumpProgCont').style.display = 'block'; 
    document.getElementById('dumpProgBar').style.width = '0%';
    fetch('/api/start_dump').then(r=>r.text()).then(t => { log(t); lastLogMsg = ""; pollStatus('DUMP'); }).catch(e=>{ log("Err: "+e); resetUI(); });
  }

  function lockChip() {
    if(confirm(t('msg_lock_warn'))) {
      toggleAllButtons(true); log("CMD: lock_chip");
      fetch('/api/lock_chip').then(r => r.text()).then(msg => { log(msg); setTimeout(() => { fetch('/api/init').then(r => getChipInfo()); }, 1500); }).catch(e => { log("Err: " + e); resetUI(); });
    }
  }

  function eraseChip() {
    if(confirm(t('msg_erase_warn'))) {
      toggleAllButtons(true); log("CMD: erase_chip");
      fetch('/api/erase_chip').then(r => r.text()).then(msg => { log(msg); setTimeout(() => { fetch('/api/init').then(r => getChipInfo()); }, 1500); }).catch(e => { log("Err: " + e); resetUI(); });
    }
  }

  function triggerUpload(action) { currentAction = action; document.getElementById('hiddenFileInput').click(); }
  function onFileSelected(input) { if (input.files && input.files[0]) startUploadProcess(input.files[0]); input.value = ''; }

  async function startUploadProcess(file) {
    toggleAllButtons(true);
    let fpc = document.getElementById('flashProgCont'); fpc.style.display = 'block';
    let fpb = document.getElementById('flashProgBar'); fpb.style.width = '0%'; fpb.style.backgroundColor = '#00c853';
    document.getElementById('flashStatusText').style.display = 'block';
    document.getElementById('flashStatusText').innerText = t('stat_parsing');

    let firmware;
    try {
        firmware = await prepareFirmwareForUpload(file);
    } catch (err) {
        log(`Parse error: ${err.message}`);
        resetUI();
        return;
    }

    // If the .hex file doesn't start at address 0x0000, the current backend
    // (task_Flash always writes from addr=0) would write the data to the
    // wrong place. For now, explicitly reject such files rather than
    // silently corrupting the flash.
    if (firmware.baseAddress !== 0) {
        log(`Error: firmware base address 0x${firmware.baseAddress.toString(16)} is not 0x0000 - unsupported`);
        resetUI();
        return;
    }

    log(`Upload: ${file.name} (${firmware.format}, ${firmware.bytes.length} bytes)`);
    document.getElementById('flashStatusText').innerText = t('stat_upload');

    let xhr = new XMLHttpRequest(); xhr.open("POST", "/upload", true);
    xhr.setRequestHeader('Content-Type', 'application/octet-stream');
    xhr.upload.onprogress = function(e) { if (e.lengthComputable) fpb.style.width = ((e.loaded / e.total) * 100) + '%'; };
    xhr.onload = function() {
      if (xhr.status === 200) {
        fpb.style.width = '0%'; fpb.style.backgroundColor = '#29b6f6';
        let preserveEl = document.getElementById('preserve-secondary-mac');
        let preserveParam = (preserveEl && !preserveEl.checked) ? '0' : '1';
        let api = (currentAction === 'FLASH') ? `/api/start_flash?preserve_mac=${preserveParam}` : '/api/start_verify';
        fetch(api).then(r => r.text()).then(t => { log(t); lastLogMsg = ""; pollStatus('FLASH'); });
      } else { log("Upload Failed"); resetUI(); }
    };
    xhr.send(firmware.bytes);
  }

  function pollStatus(mode) {
    let active = true;

    function poll() {
        if (!active) return;

        fetch('/api/status').then(r => r.json()).then(d => {
            if (!active) return; // guards against a response arriving after polling was already stopped

            let dpb = document.getElementById('dumpProgBar');
            let fpb = document.getElementById('flashProgBar');
            let fst = document.getElementById('flashStatusText');
            if(mode === 'DUMP' && dpb) dpb.style.width = d.pct + '%';
            else {
                if(fpb) fpb.style.width = d.pct + '%';
                if(fst) fst.innerText = d.msg + " (" + d.pct + "%)";
            }
            if(d.msg !== lastLogMsg) { lastLogMsg = d.msg; if(d.msg && d.msg !== "System ready.") log(d.msg); }

            if(d.msg === "DUMP_READY") {
                active = false;
                log("Download started..."); window.location.href = "/download/dump.bin"; setTimeout(resetUI, 2000);
            }
            else if(!d.msg.startsWith("BUSY")) {
                active = false;
                if(d.msg.includes("Success") && mode !== 'DUMP') { if(fpb) { fpb.style.width = '100%'; fpb.style.backgroundColor = '#00c853'; } }
                else if (d.msg.includes("Error") || d.msg.includes("Mismatch")) { if(fpb) fpb.style.backgroundColor = '#ff1744'; }
                setTimeout(resetUI, 2000);
            }
            else {
                setTimeout(poll, 250); // the next request is only scheduled AFTER this response has been processed
            }
        }).catch(e => { active = false; resetUI(); });
    }

    poll();
  }

  function resetUI() {
    toggleAllButtons(false);
    document.getElementById('flashProgCont').style.display = 'none'; 
    document.getElementById('flashStatusText').style.display = 'none';
    document.getElementById('dumpProgCont').style.display = 'none';
  }

  function startDebugPoll() { refreshDebug(); if(!debugTimer) debugTimer = setInterval(refreshDebug, 1500); }
  function stopDebugPoll() { if(debugTimer) { clearInterval(debugTimer); debugTimer = null; } }
  function debugCmd(c) { fetch('/api/debug/'+c).then(r=>r.text()).then(t=>{log("DBG: "+t); setTimeout(refreshDebug, 400); }); }
  
  function refreshDebug() {
      fetch('/api/debug/status').then(r=>r.json()).then(s => {
          let badge = document.getElementById('cpuStateBadge');
          if(badge) {
            if(s.halted) { badge.innerText = "HALTED"; badge.className = "status-badge halt"; loadRegisters(); } 
            else { badge.innerText = "RUNNING"; badge.className = "status-badge run"; }
          }
      }).catch(e=>{});
  }

  function loadRegisters() {
      fetch('/api/debug/registers').then(r=>r.json()).then(regs => {
          // DPTR handling (unchanged)
          let dptrVal = 0;
          // Fallback in case DPTR arrives as a string or needs to be built from DPH/DPL
          if(regs.DPTR) dptrVal = parseInt(regs.DPTR, 16);
          
          // Helper to set the values
          const setR = (id, val) => { 
              let el = document.getElementById('r_'+id); 
              if(el && val) el.innerText = val; 
          };

          // Set PC
          setR('PC', regs.PC);

          // Standard registers
          setR('ACC', regs.ACC); 
          setR('B', regs.B); 
          setR('PSW', regs.PSW); 
          setR('SP', regs.SP);
          
          // GPIOs
          setR('P0', regs.P0); 
          setR('P1', regs.P1); 
          setR('P2', regs.P2);
          
          // DPH / DPL individually (if present in the JSON)
          if(regs.DPH) setR('DPH', regs.DPH);
          if(regs.DPL) setR('DPL', regs.DPL);

          // Process the R0-R7 array
          if(regs.R && Array.isArray(regs.R)) {
              for(let i=0; i<8; i++) {
                  setR('R'+i, regs.R[i]);
              }
          }
      }).catch(e=>{ console.log("Reg Error", e); });
  }
  
  function jumpTo(addrStr) {
    document.getElementById('memAddr').value = addrStr;
    loadMem();
  }

  function loadMem() {
      let addr = document.getElementById('memAddr').value; let len = document.getElementById('memLen').value;
      // FIX: Use translation for loading message
      document.getElementById('hexView').innerHTML = "<div style='text-align:center; color:#666;'>" + t('msg_loading') + "</div>";
      fetch(`/api/debug/mem?addr=${addr}&len=${len}`).then(r=>r.text()).then(hex => { renderHex(addr, hex); });
  }
  
 function renderHex(startAddrStr, hexStr) {
        // 1. Convert the hex string into a byte array
        let bytes = [];
        for(let i=0; i<hexStr.length; i+=2) {
            bytes.push(parseInt(hexStr.substr(i, 2), 16));
        }
        let startAddr = parseInt(startAddrStr, 16);

        // Get the current PC (for highlighting)
        let currentPC = -1;
        let pcEl = document.getElementById('r_PC');
        if(pcEl && pcEl.innerText !== '--') {
            currentPC = parseInt(pcEl.innerText, 16);
        }

        let html = "";
        
        if (viewMode === 'hex') {
            // --- CLASSIC HEX VIEW (now 8 bytes per row!) ---
            for(let i=0; i < bytes.length; i+=8) { // Step changed from 16 to 8
                let chunk = bytes.slice(i, i+8); // Take 8 bytes at a time
                let currentAddr = (startAddr + i).toString(16).toUpperCase().padStart(4, '0');
                let hexBytes = chunk.map(b => b.toString(16).toUpperCase().padStart(2,'0')).join(" ");
                let asciiStr = chunk.map(b => (b>=32 && b<=126) ? String.fromCharCode(b) : ".").join("");
                
                // HTML-escape the ASCII column
                asciiStr = asciiStr.replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;");
                
                html += `<div class="hv-row">` +
                            `<span class="hv-addr">0x${currentAddr}</span>` +
                            `<span class="hv-bytes mode-hex">${hexBytes}</span>` +
                            `<span class="hv-ascii">${asciiStr}</span>` +
                        `</div>`;
            }
        } else {
            // --- DISASSEMBLY (ASM) VIEW ---
            let lines = disassembleBlock(startAddr, bytes);
            
            lines.forEach(line => {
                let isCurrentPC = (line.addr === currentPC);
                let rowClass = isCurrentPC ? "hv-row highlight-pc" : "hv-row";
                let marker = isCurrentPC ? "&#10148; " : "&nbsp;&nbsp;";
                
                // --- Hyperlinks for addresses (LCALL 0x1234 -> link) ---
                let asmFormatted = line.asm.replace(/(0x[0-9A-F]{4})/g, function(match) {
                    let rawAddr = match.substring(2); 
                    return `<span class="asm-link" onclick="jumpTo('${rawAddr}')">${match}</span>`;
                });

                html += `<div class="${rowClass}">` +
                            `<span class="hv-marker">${marker}</span>` +
                            `<span class="hv-addr">${line.addrStr}:</span>` +
                            `<span class="hv-bytes mode-asm">${line.hex}</span>` +
                            `<span class="hv-asm">${asmFormatted}</span>` +
                        `</div>`;
            });
        }
        
     document.getElementById('hexView').innerHTML = html;
 }  

  function setBp() {
      let addr = document.getElementById('bpAddr').value;
      if(!addr) return;
      debugCmd('bp?addr=' + addr);
      // Visual feedback
      document.getElementById('bpAddr').style.background = '#3a1c1c'; // Highlight in dark red
  }

  function clearBp() {
      debugCmd('bp?addr=off');
      document.getElementById('bpAddr').value = '';
      document.getElementById('bpAddr').style.background = '#111'; // Reset
  }

  function toggleViewMode() {
    viewMode = (viewMode === 'hex') ? 'asm' : 'hex';
    loadMem(); // Reload / re-render
  }

  const REG_ROWS = {
    xreg: { addrId: 'xregAddr', valId: 'xregVal', readUrl: '/api/debug/read',     writeUrl: '/api/debug/write' },
    sfr:  { addrId: 'sfrAddr',  valId: 'sfrVal',  readUrl: '/api/debug/sfr_read', writeUrl: '/api/debug/sfr_write' }
};

function regRead(kind) {
    const cfg = REG_ROWS[kind];
    const addr = document.getElementById(cfg.addrId).value.trim();
    if (!addr) { log(kind.toUpperCase() + ": address required"); return; }

    fetch(`${cfg.readUrl}?addr=${addr}`).then(r => r.json()).then(d => {
        document.getElementById(cfg.valId).value = d.val;
        log(`${kind.toUpperCase()} READ @ ${d.addr} = ${d.val}`);
    }).catch(e => log(`${kind.toUpperCase()} read err: ${e}`));
}

function regWrite(kind) {
    const cfg = REG_ROWS[kind];
    const addr = document.getElementById(cfg.addrId).value.trim();
    const val = document.getElementById(cfg.valId).value.trim();
    if (!addr || !val) { log(kind.toUpperCase() + ": address and value required"); return; }

    fetch(`${cfg.writeUrl}?addr=${addr}&val=${val}`).then(r => r.text()).then(t => {
        log(`${kind.toUpperCase()} WRITE @ ${addr} = ${val}: ${t}`);
    }).catch(e => log(`${kind.toUpperCase()} write err: ${e}`));
}