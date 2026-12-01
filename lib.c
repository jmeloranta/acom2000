/* 
 * Library to interface with ACOM 2000A via RS232 using libserialport.
 */

#include <stdio.h>
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <glib.h>
#include <libserialport.h>
#include "extern.h"
#include "config.h"

#define MAXLEN 255
#define DELAY 20000          // RS232 read/write delay in microseconds (20 ms)
#define MAX_READ_RETRIES 5   // Max retries (~100 ms) before aborting incomplete packet

static int debug = 0;        // Message debug prints (0 = off, 1 = on)

struct acom2000 acom2000;

/*
 * ACOM 2000A Rule 3: Hex nibbles 0x0..0xF are encoded as 0x30..0x3F ('0'..'?' in ASCII).
 */
static int acom_nibble(uint8_t c) {
  if (c >= '0' && c <= '?') return c - '0';
  return -1;
}

static int parse_acom_byte(const uint8_t *p, double *out) {
  int hi = acom_nibble(p[0]);
  int lo = acom_nibble(p[1]);
  if (hi < 0 || lo < 0) return -1;
  *out = (double)(hi * 16 + lo);
  return 0;
}

int setup_tty(struct sp_port *port) {
  if (!port) return -1;

  if (sp_set_baudrate(port, 1200) != SP_OK ||
      sp_set_bits(port, 8) != SP_OK ||
      sp_set_parity(port, SP_PARITY_NONE) != SP_OK ||
      sp_set_stopbits(port, 1) != SP_OK ||
      sp_set_flowcontrol(port, SP_FLOWCONTROL_NONE) != SP_OK) {
    fprintf(stderr, "Serial port configuration failed.\n");
    return -1;
  }
  return 0;
}

static int read_until_null(struct sp_port *port, uint8_t *buf, int maxlen) {
  int pos = 0, bytes_rd, retries = 0;
  
  while (1) {
    bytes_rd = sp_nonblocking_read(port, buf + pos, 1);
    if (bytes_rd < 0) return -1;
    if (bytes_rd == 0) {
      if (++retries > MAX_READ_RETRIES) return -2; // Timeout on incomplete packet
      g_usleep(DELAY);
      continue;
    }
    retries = 0;
    // Rule 2: Messages beginning with 8x, 90, Ax are single-byte with no address or NULL
    if (pos == 0 && buf[0] >= 0x80 && buf[0] <= 0xaf) {
      buf[1] = '\0';
      return 1;
    }
    if (pos >= maxlen - 1) return -1;
    // Rule 4: Messages end with NULL (0x00) or ENTER (0x0D)
    if (buf[pos] == '\0' || buf[pos] == '\r') {
      buf[pos] = '\0';
      break;
    }
    pos++;
  }
  return pos;
}

static int read_cmd(struct sp_port *port, uint8_t *src, uint8_t *dst, uint8_t *msg, size_t msg_size) {
  uint8_t buf[MAXLEN];
  int len = 0;

  memset(buf, 0, sizeof(buf));
  memset(msg, 0, msg_size);

  while (buf[0] == 0 && buf[1] == 0) { // eat up broken/empty messages at the start
    len = read_until_null(port, buf, MAXLEN);
    if (len < 0) return len;
  }

  if (len == 1) {
    *dst = *src = 0;
    msg[0] = buf[0];
    msg[1] = '\0';
  } else if (len >= 2) {
    *dst = buf[0];
    *src = buf[1];
    size_t payload_len = (size_t)(len - 2);
    if (payload_len >= msg_size) payload_len = msg_size - 1;
    memcpy(msg, buf + 2, payload_len);
    msg[payload_len] = '\0';
  } else {
    return -1;
  }
  return 0;
}

static int write_slow(struct sp_port *port, const uint8_t *cmd, int length) {
  if (!port) return -1;
  if (length >= MAXLEN) {
    fprintf(stderr, "ACOM2000: Attempt to send too long message.\n");
    return -1;
  }
  for (int i = 0; i < length; i++) {
    if (sp_nonblocking_write(port, &cmd[i], 1) < 0) {
      fprintf(stderr, "Device write error.\n");
      return -1;
    }
    sp_drain(port);
    g_usleep(DELAY);
  }
  return 0;
}

/*
 * Addresses:
 *  0x40 - 0x4f: amplifiers
 *  0x50 - 0x5f: antenna controllers
 *  0x60 - 0x6f: transceivers
 *  0x70 - 0x7f: computers
 */

static int send_cmd(struct sp_port *port, uint8_t src, uint8_t dst, const uint8_t *msg) {
  uint8_t buf[MAXLEN];
  size_t msg_len;

  if (!port || !msg) return -1;
  msg_len = strlen((const char *)msg);
  if (msg_len + 3 >= MAXLEN) return -1;

  buf[0] = dst;
  buf[1] = src;
  memcpy(buf + 2, msg, msg_len + 1); // includes null terminator
  return write_slow(port, buf, (int)msg_len + 3);
}

int set_operate(struct sp_port *port) {
  if (send_cmd(port, COMPUTER, AMPLIFIER, (const uint8_t *)"O") < 0) return -1;
  acom2000.opr_stby = 1;
  acom2000.fault_code = 0;
  acom2000.fault_param = 0;
  g_usleep(1000000); // 1 second
  return 0;
}

int set_standby(struct sp_port *port) {
  if (send_cmd(port, COMPUTER, AMPLIFIER, (const uint8_t *)"S") < 0) return -1;
  acom2000.opr_stby = 0;
  acom2000.fault_code = 0;
  acom2000.fault_param = 0;
  g_usleep(1000000); // 1 second
  return 0;
}

int process_data(struct sp_port *port) {
  uint8_t src, dst, msg[MAXLEN];
  double tmp = 0.0, tmp2 = 0.0, tmp3 = 0.0;
  int waiting;
  
  if (!port) return -1;

  waiting = sp_input_waiting(port);
  if (waiting < 0) return -1; // Port disconnected

  while (sp_input_waiting(port) > 0) {
    int rc = read_cmd(port, &src, &dst, msg, sizeof(msg));
    if (rc == -2) break; // Incomplete packet; wait for next poll cycle
    if (rc < 0) return -1;

    if (src == 0 && dst == 0) { // single byte cmd for RCU LEDs
      if (msg[0] >= 0x80 && msg[0] <= 0x90) acom2000.led_fwd = msg[0] - 0x80;
      else if (msg[0] >= 0xa0 && msg[0] <= 0xa8) acom2000.led_refl = msg[0] - 0xa0;
      else if (debug) fprintf(stderr, "Unknown single byte command %x\n", msg[0]);
      continue;
    }

    int is_amp = (src == AMPLIFIER);
    int is_acu = (src >= 0x50 && src <= 0x5f);

    if ((!is_amp && !(is_acu && msg[0] == 'E')) || (dst != COMPUTER && dst != BROADCAST)) {
      if (debug) fprintf(stderr, "Message from %2x to %2x - ignored.\n", src, dst);
      continue;
    }

    size_t len = strlen((const char *)msg);
    int has_xx = (len >= 3 && parse_acom_byte(&msg[1], &tmp) == 0);
    int has_yy = (len >= 5 && parse_acom_byte(&msg[3], &tmp2) == 0);
    if (has_xx && has_yy) {
      tmp3 = tmp * 256.0 + tmp2;
    }

    switch (msg[0]) {
    case 'O': // Switched to operate
      acom2000.opr_stby = 1;
      acom2000.fault_code = 0;
      acom2000.fault_param = 0;
      if (debug) fprintf(stderr, "Switch to operate.\n");
      break;
    case 'S': // Switched to standby
      acom2000.opr_stby = 0;
      acom2000.fault_code = 0;
      acom2000.fault_param = 0;
      if (debug) fprintf(stderr, "Switch to standby.\n");
      break;
    case 'L': // Amplifier is on the network identifier
      acom2000.address = src;
      if (debug) fprintf(stderr, "Amplifier network address = %2x\n", src);
      break;
    case 'E': // Amplifier or ACU fault: Exx,yy
      if (has_xx) {
        acom2000.fault_code = (uint8_t)tmp;
        acom2000.fault_param = has_yy ? (uint8_t)tmp2 : 0;
        if (debug) {
          fprintf(stderr, "Fault E%02x (param %02x) from %02x\n",
                  acom2000.fault_code, acom2000.fault_param, src);
        }
      }
      break;
    case 'I': // Air temperature: RCU bars x 10 deg.C
      if (len >= 2) {
        int bars = acom_nibble(msg[1]);
        if (bars >= 0) {
          acom2000.amp_temp = bars * 10.0;
          if (debug) fprintf(stderr, "Amplifier temperature = %lf\n", acom2000.amp_temp);
        }
      }
      break;
    case 'b': // Bias voltage (V)
      if (has_xx) acom2000.bias = tmp / 2.0;
      break;      
    case 'e': // DC input (W)
      if (has_xx && has_yy) acom2000.dc_input = tmp * tmp2 * 0.16;
      break;      
    case 'f': // drive (W)
      if (has_xx) acom2000.drive = tmp * tmp / 512.0;
      break;      
    case 'h': // frequency (kHz)
      if (has_xx && has_yy) acom2000.freq = tmp3 * 2.0;
      break;      
    case 'i': // forward power (W)
      if (has_xx) {
        acom2000.rcu_active = 0;
        acom2000.fwd_power = tmp * tmp / 16.0;
      }
      break;
    case 'j': // filament voltage (V)
      if (has_xx) acom2000.fil_volt = tmp / 16.0;
      break;
    case 'k': // power gain (dB)
      if (has_xx && has_yy && tmp2 != 0.0 && tmp != 0.0) {
        acom2000.power_gain = 10.0 * log10((tmp * tmp) / (tmp2 * tmp2) * 32.0);
      }
      break;      
    case 'l': // High voltage (V)
      if (has_xx) acom2000.hv = tmp * 16.0;
      break;            
    case 'm': // IF front tube (A)
      if (has_xx) acom2000.if_front = tmp / 16.0;
      break;
    case 'n': // IF rear tube (A)
      if (has_xx) acom2000.if_rear = tmp / 16.0;
      break;
    case 'o': // I grid (mA)
      if (has_xx) acom2000.grid_i = tmp / 10.0;
      break;
    case 'p': // I plate (mA)
      if (has_xx) acom2000.plate_i = tmp * 10.0;
      break;
    case 'q': // I screen (mA)
      if (has_xx) acom2000.screen_i = tmp;
      break;
    case 'r': // mains voltage (V)
      if (has_xx) acom2000.mains_v = tmp * 10.0 / 8.0;
      break;
    case 's': // plate RF voltage (V)
      if (has_xx) acom2000.plate_v = tmp * 12.0;
      break;
    case 't': // Reflected power (W)
      if (has_xx) {
        acom2000.rcu_active = 0;
        acom2000.refl_power = tmp * tmp / 100.0;
      }
      break;
    case 'w': // screen voltage (V)
      if (has_xx) acom2000.screen_v = tmp * 2.0;
      break;
    case 'x': // front tube temp (C)
      if (has_xx) acom2000.temp_f = (tmp - 136.0) * 2.0;
      break;
    case 'y': // rear tube temp (C)
      if (has_xx) acom2000.temp_r = (tmp - 136.0) * 2.0;
      break;
    case 'z': // VSWR
      if (has_xx && has_yy && tmp != 0.0) {
        double denom = 2.5 * tmp - tmp2;
        if (denom != 0.0) {
          acom2000.vswr = (2.5 * tmp + tmp2) / denom;
        }
      }
      break;
    case 'U':
      if (has_xx) acom2000.rcu_status = (uint8_t)tmp;
      break;
    case 'M':
      if (len >= 2 && msg[1] == 'M') {
        acom2000.rcu_active = 1; // RCU is in MEASURE, can't measure from PC
        if (debug) fprintf(stderr, "RCU active - can't measure from computer.\n");
      }
      break;
    case 'V': // Error state: 0 = no error, 1 = stop drive power, 2 = drive power too high,
              // 3 = loss of user data, 4 = battery warning
      if (len >= 2 && msg[1] >= '0' && msg[1] <= '9') {
        acom2000.error = msg[1] - '0';
        if (acom2000.error == 0) {
          acom2000.fault_code = 0;
          acom2000.fault_param = 0;
        }
        if (debug) fprintf(stderr, "Error state = %x.\n", acom2000.error);
      }
      break;
    case 'W':
      if (len >= 7 && msg[1] == '1' && msg[6] >= '0' && msg[6] <= '9') {
        // 2-3 = xx (segment), 4 = a (antenna), 5 = u (DEF/USR), 6 = b (band)
        acom2000.band = msg[6] - '0';
        if (debug) fprintf(stderr, "Current band = %x.\n", acom2000.band);
      }
      break;
    default:
      break;
    }
  }
  return 0;
}

int start_measurement(struct sp_port *port, uint8_t a, uint8_t b) {
  uint8_t buf[4] = { 'M', a, b, '\0' };
  acom2000.rcu_active = 0;
  return send_cmd(port, COMPUTER, AMPLIFIER, buf);
}

int stop_measurement(struct sp_port *port) {
  return send_cmd(port, COMPUTER, AMPLIFIER, (const uint8_t *)"MM");
}

int request_band(struct sp_port *port) {
  return send_cmd(port, COMPUTER, AMPLIFIER, (const uint8_t *)"W7");
}
