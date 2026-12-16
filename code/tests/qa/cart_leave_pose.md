# Cart leave pose QA

After a driver climbed down, the server could keep a cart pose many metres
from where the cart stood, so native boarding (measured from that pose) and
scripts reading `cart.position` failed. The driver's client now sends where
it stepped the cart with its climb down, and the server stands the cart
there before taking it over.

Build `KCDCServer` and `KCDCClient` with `builds\build.bat <target> 64`, the
client with `-DKCDC_AGENT_TESTING=ON`. Run
`code\tests\qa\start_cart_leave_pose.ps1` from the mod checkout (pass
`-RuntimeRoot` when the checkout is not under the Framework). It stages a
server and a `CartDriverQA` client into the permanent QA slots.

Every fixture line goes to chat and to the server log with `[cartqa]`.

1. Five seconds after the player is ready the fixture spawns a `cart_b` in
   front of them and seats them at the reins. On open ground (`/tp 900 3300`
   then `/cartqa setup`), trot for 20-30 s, stop and climb down at once.
2. Check the `driving` lines. The lead point should stay within a few metres
   of the player. Include a slope and check that the reported height changes
   with the ground. Stay still for eight seconds after climbing down.
3. `climbed down +0 s`, `+2.6 s` and `+8 s` must stay at that same few
   metres; before the fix a loaded server could report 6-19 m and never
   catch up. When the server's pose had fallen behind, the server log reads
   `Cart <id> stands where its driver left it, <n> m from the last pose
   uploaded`.
4. Board again with the game's prompt: `/cartqa behind [metres]` stands you
   behind the cart; walk up beside it until the game shows its mount prompt
   and press E. The server seats you (`<name> entered seat ...`) though you
   stand metres from the lead point, as the distance is now measured from
   the cart's body.

Repeat with `/cartqa setup wagon_b_covered`. To simulate stale uploads on
either model, use `/cartqa churn` once seated, before setting off. This
alternates the speed cap every 10 ms so the server can reject uploads from
an earlier state. Confirm the logged distance grows beyond 8 m while
driving, then stop and climb down. The same post-exit checks must pass.
Churn stops on driver exit, on setup, or with `/cartqa churn off`.

Stop the server and the game, and release both slots, when finished.
