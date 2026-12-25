package main

import (
	"crypto/sha256"
	"encoding/json"
	"sync"
	"time"
)

func dailyReset(data []byte, now time.Time) time.Time {
	var reply struct {
		Error    string `json:"error"`
		ResetsAt int64  `json:"resetsAt"`
	}
	if json.Unmarshal(data, &reply) != nil || reply.Error != "free_daily_limit" {
		return time.Time{}
	}
	reset := time.UnixMilli(reply.ResetsAt).UTC()
	if !reset.After(now) || reset.After(now.Add(24*time.Hour)) {
		return time.Time{}
	}
	return reset
}

type capEntry struct {
	generation   [32]byte
	until, probe time.Time
}

type dailyCaps struct {
	mu       sync.Mutex
	profiles map[string]capEntry
}

func credentialGeneration(c credential) [32]byte {
	return sha256.Sum256([]byte(c.Lane + "\x00" + c.Host + "\x00" + c.Token))
}

func (c *dailyCaps) blocked(profile string, generation [32]byte, now time.Time, newEvent bool) bool {
	c.mu.Lock()
	defer c.mu.Unlock()
	entry, ok := c.profiles[profile]
	if !ok {
		return false
	}
	if generation != entry.generation || !now.Before(entry.until) {
		delete(c.profiles, profile)
		return false
	}
	if newEvent && !now.Before(entry.probe) {
		entry.probe = now.Add(15 * time.Minute)
		c.profiles[profile] = entry
		return false
	}
	return true
}

func (c *dailyCaps) note(profile string, generation [32]byte, now, until time.Time) {
	c.mu.Lock()
	defer c.mu.Unlock()
	if until.IsZero() {
		delete(c.profiles, profile)
		return
	}
	if c.profiles == nil {
		c.profiles = make(map[string]capEntry)
	}
	// Pairings are bounded to 100. Drop expired generations as they churn.
	if len(c.profiles) >= 128 {
		for p, e := range c.profiles {
			if !now.Before(e.until) {
				delete(c.profiles, p)
			}
		}
		if len(c.profiles) >= 128 {
			for p := range c.profiles {
				delete(c.profiles, p)
				break
			}
		}
	}
	c.profiles[profile] = capEntry{generation, until, now.Add(15 * time.Minute)}
}

type deliveryAttemptKey struct{}
type dailyCheckedKey struct{}
