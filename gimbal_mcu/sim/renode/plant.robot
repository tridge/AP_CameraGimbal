*** Settings ***
Library    plant_scenarios.py
Test Timeout    10 minutes

*** Test Cases ***
RN-09
    Check Plant    deterministic_replay

RN-10
    Check Plant    tracking_and_expiry

RN-11
    Check Plant    corrupt_exchanges
