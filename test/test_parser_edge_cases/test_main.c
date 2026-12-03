#include "../common/domain1_test.h"

void setUp(void) { grbl_test_start(); }
void tearDown(void) { grbl_test_stop(); }

static const d1_case_t cases[] = {
	// G/M command code range and uint16_t non-wrapping checks
	D1_CASE("P1011-001", "G256 X10", "error:20\r\n", false),
	D1_CASE("P1011-002", "G65536 X10", "error:20\r\n", false),
	D1_CASE("P1011-003", "G-256 X10", "error:20\r\n", false),
	D1_CASE("P1011-004", "G-1 X10", "error:20\r\n", false),
	D1_CASE("P1011-005", "M256", "error:20\r\n", false),
	D1_CASE("P1011-006", "M65536", "error:20\r\n", false),
	D1_CASE("P1011-007", "M-256", "error:20\r\n", false),
	D1_CASE("P1011-008", "G65535 X10", "error:20\r\n", false),
	// Sub-hundredth fractional command suffixes must not silently round to 0
	D1_CASE("P1011-009", "G0.001 X10", "error:23\r\n", false),
	D1_CASE("P1011-010", "G1.001 X10 F100", "error:23\r\n", false),
	D1_CASE("P1011-011", "M3.001", "error:23\r\n", false),
	D1_CASE("P1011-012", "G38.001 X10 F100", "error:20\r\n", false),
	// prt_atof() uint32_t integer overflow checks
	D1_CASE("P1011-013", "G1 X4294967296 F100", "error:2\r\n", false),
	D1_CASE("P1011-014", "G1 X99999999999999999999999999999999999999999999999999 F100", "error:2\r\n", false),
	D1_CASE("P1011-015", "G1 X-99999999999999999999999999999999999999999999999999 F100", "error:2\r\n", false),
	D1_CASE("P1011-016", "G1 Y99999999999999999999999999999999999999999999999999 Z99999999999999999999999999999999999999999999999999 F100", "error:2\r\n", false),
	D1_CASE("P1011-017", "G1 X10 F99999999999999999999999999999999999999999999999999", "error:2\r\n", false),
	D1_CASE("P1011-018", "G4 P99999999999999999999999999999999999999999999999999", "error:2\r\n", false),
	D1_CASE("P1011-019", "G2 X10 Y10 I99999999999999999999999999999999999999999999999999 F100", "error:2\r\n", false),
	// Valid numeric and subcode edge cases remain accepted
	D1_CASE("P1011-020", "G0.0 X10", "ok\r\n", false),
	D1_CASE("P1011-021", "G1.00 X10 F100", "ok\r\n", false),
	D1_CASE("P1011-022", "G1 X100.123456789012345 F100", "ok\r\n", false),
	D1_CASE("P1011-023", "G1 X00000000000010 F100", "ok\r\n", false),
	D1_CASE("P1011-024", "G43.1 Z1", "ok\r\n", false),
	D1_CASE("P1011-025", "G92.1", "ok\r\n", false),
};

D1_CASE_FIXTURE(cases)
