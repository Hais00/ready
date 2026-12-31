#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
# E2E Test Suite Canonical Runner for Ready-macOS eGPU Vulkan GUI

set -eo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

cd "${PROJECT_ROOT}"

# Color output helpers
BOLD='\033[1m'
GREEN='\033[0;32m'
BLUE='\033[0;34m'
YELLOW='\033[0;33m'
RED='\033[0;31m'
NC='\033[0m' # No Color

echo -e "${BOLD}${BLUE}================================================================${NC}"
echo -e "${BOLD}${BLUE}   Ready-macOS 4-Tier E2E Test Suite Runner       ${NC}"
echo -e "${BOLD}${BLUE}================================================================${NC}"

FILTER_PATTERN="E2ETests"

# Parse CLI arguments
while [[ $# -gt 0 ]]; do
    case "$1" in
        --tier)
            case "$2" in
                1|tier1|Tier1)
                    FILTER_PATTERN="Tier1"
                    ;;
                2|tier2|Tier2)
                    FILTER_PATTERN="Tier2"
                    ;;
                3|tier3|Tier3)
                    FILTER_PATTERN="Tier3"
                    ;;
                4|tier4|Tier4)
                    FILTER_PATTERN="Tier4"
                    ;;
                all|ALL)
                    FILTER_PATTERN="E2ETests"
                    ;;
                *)
                    echo -e "${YELLOW}Unknown tier '$2', defaulting to all E2ETests.${NC}"
                    FILTER_PATTERN="E2ETests"
                    ;;
            esac
            shift 2
            ;;
        --filter)
            FILTER_PATTERN="$2"
            shift 2
            ;;
        --help|-h)
            echo "Usage: $0 [--tier <1|2|3|4|all>] [--filter <regex>]"
            exit 0
            ;;
        *)
            echo -e "${YELLOW}Passing extra argument '$1' to swift test...${NC}"
            FILTER_PATTERN="$1"
            shift
            ;;
    esac
done

echo -e "${BOLD}Project Root:${NC} ${PROJECT_ROOT}"
echo -e "${BOLD}Active Filter:${NC} ${FILTER_PATTERN}"
echo -e "${BOLD}Running:${NC} swift test --filter ${FILTER_PATTERN}"
echo ""

START_TIME=$(date +%s)

if swift test --filter "${FILTER_PATTERN}"; then
    END_TIME=$(date +%s)
    ELAPSED=$((END_TIME - START_TIME))
    echo ""
    echo -e "${BOLD}${GREEN}================================================================${NC}"
    echo -e "${BOLD}${GREEN}   ✔ ALL E2E TESTS PASSED SUCCESSFULLY in ${ELAPSED}s!         ${NC}"
    echo -e "${BOLD}${GREEN}================================================================${NC}"
    exit 0
else
    END_TIME=$(date +%s)
    ELAPSED=$((END_TIME - START_TIME))
    echo ""
    echo -e "${BOLD}${RED}================================================================${NC}"
    echo -e "${BOLD}${RED}   ✖ E2E TEST SUITE EXECUTION FAILED in ${ELAPSED}s            ${NC}"
    echo -e "${BOLD}${RED}================================================================${NC}"
    exit 1
fi
