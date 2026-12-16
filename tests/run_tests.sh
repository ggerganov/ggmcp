#!/bin/bash

# Simplified end-to-end tests for ggmcp
GG_PATH="$1"

if [ -z "$GG_PATH" ] || [ ! -x "$GG_PATH" ]; then
    echo "Error: ggmcp binary not found or not executable: $GG_PATH"
    exit 1
fi

PORT=19900
BASE="http://127.0.0.1:$PORT"
MCP="$BASE/mcp"

# Start server once
$GG_PATH --quiet --port $PORT &
SERVER_PID=$!
sleep 2

cleanup() {
    kill $SERVER_PID 2>/dev/null || true
    sleep 0.5
    kill -9 $SERVER_PID 2>/dev/null || true
}
trap cleanup EXIT INT TERM

passed=0
failed=0

check() {
    local desc="$1"
    local result="$2"
    if [ "$result" = "0" ]; then
        echo "✓ $desc"
        ((passed++))
    else
        echo "✗ $desc"
        ((failed++))
    fi
}

echo "Running ggmcp end-to-end tests..."
echo ""

# Test 1: Health endpoint
curl -s "$BASE/health" | grep -q '"status":"ok"'
check "Health endpoint" $?

# Test 2: Index page
curl -s "$BASE/" | grep -q "ggmcp"
check "Index page" $?

# Test 3: Initialize and get session
INIT_RESP=$(curl -s -i "$MCP" \
    -H "Content-Type: application/json" \
    -d '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"test","version":"1.0"}}}')

echo "$INIT_RESP" | grep -q "Mcp-Session-Id:"
check "Initialize returns session ID" $?

SESSION=$(echo "$INIT_RESP" | grep -i "mcp-session-id:" | cut -d' ' -f2 | tr -d '\r\n')

# Test 4: Tools list
TOOLS=$(curl -s "$MCP" \
    -H "Content-Type: application/json" \
    -H "Mcp-Session-Id: $SESSION" \
    -d '{"jsonrpc":"2.0","id":2,"method":"tools/list"}')

echo "$TOOLS" | grep -q '"mcp-hello"'
check "Tools list includes mcp-hello" $?

echo "$TOOLS" | grep -q '"mcp-echo"'
check "Tools list includes mcp-echo" $?

echo "$TOOLS" | grep -q '"mcp-read"'
check "Tools list includes mcp-read" $?

# Test 5: Echo tool
ECHO=$(curl -s "$MCP" \
    -H "Content-Type: application/json" \
    -H "Mcp-Session-Id: $SESSION" \
    -d '{"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"mcp-echo","arguments":{"message":"test123"}}}')

echo "$ECHO" | grep -q "test123"
check "Echo tool works" $?

# Test 6: Hello tool
HELLO=$(curl -s "$MCP" \
    -H "Content-Type: application/json" \
    -H "Mcp-Session-Id: $SESSION" \
    -d '{"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"mcp-hello","arguments":{"name":"World"}}}')

echo "$HELLO" | grep -q "Hello, World"
check "Hello tool works" $?

# Test 7: UTC now
UTC=$(curl -s "$MCP" \
    -H "Content-Type: application/json" \
    -H "Mcp-Session-Id: $SESSION" \
    -d '{"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"mcp-utc_now","arguments":{}}}')

echo "$UTC" | grep -q "epoch_millis"
check "UTC now tool works" $?

# Test 8: Ping
PING=$(curl -s "$MCP" \
    -H "Content-Type: application/json" \
    -H "Mcp-Session-Id: $SESSION" \
    -d '{"jsonrpc":"2.0","id":6,"method":"ping"}')

echo "$PING" | grep -q '"result"'
check "Ping works" $?

# Test 9: Unknown method
UNKNOWN=$(curl -s "$MCP" \
    -H "Content-Type: application/json" \
    -H "Mcp-Session-Id: $SESSION" \
    -d '{"jsonrpc":"2.0","id":7,"method":"unknown/method"}')

echo "$UNKNOWN" | grep -q '"code":-32601'
check "Unknown method returns error" $?

# Test 10: GET /mcp returns 405
GET_CODE=$(curl -s -o /dev/null -w "%{http_code}" "$MCP")
[ "$GET_CODE" = "405" ]
check "GET /mcp returns 405" $?

# Test 11: Resources list (should be empty)
RESOURCES=$(curl -s "$MCP" \
    -H "Content-Type: application/json" \
    -H "Mcp-Session-Id: $SESSION" \
    -d '{"jsonrpc":"2.0","id":8,"method":"resources/list"}')

echo "$RESOURCES" | grep -q '"resources":\[\]'
check "Resources list is empty" $?

# Test 12: Prompts list (should be empty)
PROMPTS=$(curl -s "$MCP" \
    -H "Content-Type: application/json" \
    -H "Mcp-Session-Id: $SESSION" \
    -d '{"jsonrpc":"2.0","id":9,"method":"prompts/list"}')

echo "$PROMPTS" | grep -q '"prompts":\[\]'
check "Prompts list is empty" $?

# Test 13: DELETE session (do this last)
DELETE_CODE=$(curl -s -o /dev/null -w "%{http_code}" -X DELETE "$MCP" \
    -H "Mcp-Session-Id: $SESSION")
[ "$DELETE_CODE" = "200" ]
check "DELETE session returns 200" $?

echo ""
echo "========================================"
echo "Passed: $passed"
echo "Failed: $failed"
echo "========================================"

if [ $failed -eq 0 ]; then
    exit 0
else
    exit 1
fi