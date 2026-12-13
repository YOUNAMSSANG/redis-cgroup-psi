# Tests for PSI (Pressure Stall Information) based early eviction (src/psi.c).
# Real memory pressure cannot be created reliably in CI, so these tests check
# the configs, the INFO fields and the startup / runtime policy rules.

proc psi_policy {} {
    lindex [r config get maxmemory-policy] 1
}

start_server {tags {"psi"}} {
    test {PSI configs have the expected defaults} {
        assert_equal yes [lindex [r config get psi-memory-evict-on-pressure] 1]
        assert_equal 10 [lindex [r config get psi-memory-threshold] 1]
        assert_equal 10 [lindex [r config get psi-memory-shrink-percent] 1]
    }

    test {PSI threshold and shrink percent only accept 1 to 50} {
        foreach cfg {psi-memory-threshold psi-memory-shrink-percent} {
            foreach bad {0 51 100} {
                catch {r config set $cfg $bad} err
                assert_match {*between 1 and 50*} $err
            }
            r config set $cfg 1
            r config set $cfg 50
            r config set $cfg 10
            assert_equal 10 [lindex [r config get $cfg] 1]
        }
    }

    test {INFO memory reports all PSI fields} {
        set info [r info memory]
        foreach field {psi_available psi_memory_some_avg10 psi_memory_full_avg10
                       psi_memory_threshold psi_pressure_active psi_eviction_action
                       psi_eviction_limit psi_pressure_count} {
            assert_match "*$field:*" $info
        }
        assert_equal 10 [s psi_memory_threshold]
    }

    if {[s psi_available] == 1} {
        test {PSI sets allkeys-lru when no memory config was given} {
            assert_equal allkeys-lru [psi_policy]
        }

        test {Disabling PSI eviction restores noeviction, enabling sets allkeys-lru again} {
            r config set psi-memory-evict-on-pressure no
            assert_equal noeviction [psi_policy]
            assert_equal 0 [s psi_eviction_limit]
            r config set psi-memory-evict-on-pressure yes
            assert_equal allkeys-lru [psi_policy]
        }

        test {A policy set with CONFIG SET is never changed by PSI} {
            r config set maxmemory-policy volatile-lru
            r config set psi-memory-evict-on-pressure no
            assert_equal volatile-lru [psi_policy]
            r config set psi-memory-evict-on-pressure yes
            assert_equal volatile-lru [psi_policy]
        }

        test {PSI values are reported while the feature is disabled} {
            r config set psi-memory-evict-on-pressure no
            assert_equal 1 [s psi_available]
            assert_equal none [s psi_eviction_action]
            r config set psi-memory-evict-on-pressure yes
        }
    } else {
        test {CONFIG SET yes is rejected when PSI is not available, even if already yes} {
            catch {r config set psi-memory-evict-on-pressure yes} err
            assert_match {*PSI is not available*} $err
        }

        test {Enabling PSI eviction fails when PSI is not available} {
            assert_equal unavailable [s psi_eviction_action]
            r config set psi-memory-evict-on-pressure no
            catch {r config set psi-memory-evict-on-pressure yes} err
            assert_match {*PSI is not available*} $err
        }
    }
}

start_server {tags {"psi"} overrides {maxmemory-policy noeviction}} {
    test {PSI keeps noeviction when the user configured it} {
        assert_equal noeviction [psi_policy]
    }
}

start_server {tags {"psi"} overrides {maxmemory 100mb}} {
    test {PSI keeps the default policy when the user configured maxmemory} {
        assert_equal noeviction [psi_policy]
    }
}

start_server {tags {"psi"} overrides {psi-memory-evict-on-pressure no}} {
    test {PSI does not change the policy when the feature starts disabled} {
        assert_equal noeviction [psi_policy]
        assert {[s psi_eviction_action] in {none unavailable}}
    }
}

start_server {tags {"psi external:skip"}} {
    if {[s psi_available] == 1} {
        test {CONFIG REWRITE does not save the policy chosen by PSI} {
            assert_equal allkeys-lru [psi_policy]
            r config rewrite
            restart_server 0 true false
            assert_equal allkeys-lru [psi_policy]
            r config set psi-memory-evict-on-pressure no
            assert_equal noeviction [psi_policy]
            r config set psi-memory-evict-on-pressure yes
        }

        test {CONFIG REWRITE saves noeviction set by the user} {
            r config set maxmemory-policy noeviction
            r config rewrite
            restart_server 0 true false
            assert_equal noeviction [psi_policy]
        }
    }
}

start_server {tags {"psi"}} {
    if {[s psi_available] == 1} {
        test {CONFIG SET of the policy PSI chose makes it the user's} {
            assert_equal allkeys-lru [psi_policy]
            r config set maxmemory-policy allkeys-lru
            r config set psi-memory-evict-on-pressure no
            assert_equal allkeys-lru [psi_policy]
            r config set psi-memory-evict-on-pressure yes
        }
    }
}

start_server {tags {"psi external:skip"}} {
    if {[s psi_available] == 1} {
        test {CONFIG REWRITE keeps maxmemory 0 set by the user} {
            r config set maxmemory 100mb
            r config set psi-memory-evict-on-pressure no
            r config set psi-memory-evict-on-pressure yes
            assert_equal noeviction [psi_policy]
            r config set maxmemory 0
            r config rewrite
            restart_server 0 true false
            assert_equal 0 [lindex [r config get maxmemory] 1]
            assert_equal noeviction [psi_policy]
        }
    }
}

start_server {tags {"psi external:skip"}} {
    if {[s psi_available] == 1} {
        test {CONFIG REWRITE keeps the policy PSI chose once maxmemory is the user's} {
            assert_equal allkeys-lru [psi_policy]
            r config set maxmemory 100mb
            r config rewrite
            restart_server 0 true false
            assert_equal allkeys-lru [psi_policy]
        }
    }
}
