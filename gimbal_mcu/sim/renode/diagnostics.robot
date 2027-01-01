*** Settings ***
Library    scenarios.py
Test Timeout    60 seconds

*** Test Cases ***
RN-01
    Check Diagnostic    cold_and_warm_boot

RN-02
    Check Diagnostic    thousand_interrupts

RN-03
    Check Diagnostic    every_uart_split

RN-04
    Check Diagnostic    uart_recovery

RN-05
    Check Diagnostic    sample_age_boundary

RN-06
    Check Diagnostic    missed_deadline

RN-07
    Check Diagnostic    permanent_inhibit

RN-08
    Check Diagnostic    negative_controls
