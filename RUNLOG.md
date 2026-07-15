# Experiment Run Log

**Run 1**
* **Profile:** B.json
* **Delay_ms:** 90
* **Miss %:** 1.47% (INVALID)
* **Overhead:** 1.74x
* **Changes & Why:** Backed off the NACK cooldown to 40ms to fix the bandwidth issue, but the delay in requesting lost packets caused them to arrive after the 90ms deadline on Profile B. Bandwidth was safe, but latency was too slow.

**Run 2**
* **Profile:** B.json
* **Delay_ms:** 90
* **Miss %:** 1.00% (VALID)
* **Overhead:** 1.82x
* **Changes & Why:** Implemented "Smart NACKs" (wait 30ms for reordering, 65ms cooldown) and a 75%-coverage dual-layer FEC. This maximized our bandwidth budget (~1.82x) to instantly repair most drops via XOR, while safely requesting burst-drop replacements. Locked in as our worst-case delay.

**Run 3**
* **Profile:** A.json
* **Delay_ms:** 41
* **Miss %:** 0.53% (VALID)
* **Overhead:** 1.81x
* **Changes & Why:** Stressed the same final architecture on Profile A to find the lowest possible valid delay. The system smoothly passed at 41ms.