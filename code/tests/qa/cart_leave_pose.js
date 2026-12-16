"use strict";

// Loaded only into the isolated QA runtime by start_cart_leave_pose.ps1.
module.exports = function installCartLeavePoseQA(commands) {
    let cartId = null;
    let driving = null;
    let timer = null;
    let churn = null;

    const distance = (a, b) => Math.hypot(a.x - b.x, a.y - b.y, a.z - b.z);

    function report(line) {
        console.log(`[cartqa] ${line}`);
        for (const player of Player.all()) Chat.sendToPlayer(player, `[cartqa] ${line}`);
    }

    function measure(label, player) {
        const cart = cartId === null ? null : Cart.getById(cartId);
        if (!cart || !player) return;
        const p = cart.position;
        report(`${label}: player->cart.position ${distance(p, player.position).toFixed(2)} m, cart at ${p.x.toFixed(1)}, ${p.y.toFixed(1)}, ${p.z.toFixed(1)}`);
    }

    function stopDrive() {
        clearInterval(timer);
        timer = null;
        driving = null;
        clearInterval(churn);
        churn = null;
    }

    function setUp(player, model = "cart_b") {
        if (!["cart_b", "wagon_b_covered"].includes(model)) throw new Error("Choose cart_b or wagon_b_covered.");
        const facing = player.rotation.rotateVector(new Vector3(0, 1, 0));
        const length = Math.hypot(facing.x, facing.y);
        if (!player.ready || length < 0.001) throw new Error("Wait until your character is ready.");
        const position = new Vector3(player.position.x + facing.x / length * 7, player.position.y + facing.y / length * 7, player.position.z);
        stopDrive();
        const previous = cartId;
        cartId = null;
        if (previous !== null) Cart.getById(previous)?.destroy();
        const cart = Cart.spawn(model, position, player.rotation, player.virtualWorld);
        cartId = cart.id;
        report(`spawned cart ${cart.id}; seating ${player.nickname} at the reins: ${cart.putPlayer(player, "driver")}`);
    }

    commands.add({
        name: "cartqa",
        summary: "The server's cart pose after its driver climbs down.",
        usage: ["/cartqa setup [cart_b|wagon_b_covered]", "/cartqa churn [off]", "/cartqa behind [metres]", "/cartqa measure"],
        run({ player, args, reply }) {
            const action = args[0] || "measure";
            if (action === "setup") {
                setUp(player, args[1]);
                return;
            }
            if (action === "churn") {
                // Every write forces the cart's state, which bumps its epoch: the driver's
                // uploads in flight are refused until their client hears of it, the way a
                // loaded server falls behind. A stale server pose to leave the cart at.
                clearInterval(churn);
                churn = null;
                if (args[1] !== "off") {
                    if (!driving) throw new Error("Take the reins first.");
                    let flip = false;
                    churn = setInterval(() => {
                        const cart = cartId === null ? null : Cart.getById(cartId);
                        if (cart) cart.maxSpeed = (flip = !flip) ? 7 : 6.99;
                    }, 10);
                }
                reply.line(`churn ${churn ? "on" : "off"}`);
                return;
            }
            if (action === "behind") {
                // Behind the bed, where the game's rail prompt (the back mount point) is used from.
                const cart = cartId === null ? null : Cart.getById(cartId);
                if (!cart) throw new Error("Set up a cart first: /cartqa setup");
                const ahead = cart.rotation.rotateVector(new Vector3(0, 1, 0));
                const length = Math.hypot(ahead.x, ahead.y) || 1;
                const back = Number(args[1] || 5.5);
                const spot = new Vector3(cart.position.x - ahead.x / length * back, cart.position.y - ahead.y / length * back, cart.position.z);
                player.teleport(spot, "behind the cart");
                setTimeout(() => measure("behind the cart", player), 1500);
                return;
            }
            measure("on request", player);
            reply.line("measured");
        },
    });

    Events.on("cartEnter", (cart, player, seat) => {
        if (cart.id === cartId && player) measure(`${player.nickname} entered seat ${seat}`, player);
        if (cart.id !== cartId || seat !== "driver" || !player) return;
        driving = player;
        clearInterval(timer);
        timer = setInterval(() => measure("driving", driving), 2000);
    });

    Events.on("cartExit", (cart, player, seat) => {
        if (cart.id !== cartId || seat !== "driver" || !player) return;
        stopDrive();
        const exited = cart.id;
        measure("climbed down +0 s", player);
        for (const seconds of [2.6, 8]) {
            setTimeout(() => {
                if (cartId === exited && !driving) measure(`climbed down +${seconds} s`, player);
            }, seconds * 1000);
        }
    });

    Events.on("playerReady", player => {
        setTimeout(() => {
            try {
                setUp(player);
            } catch (error) {
                report(`setup failed: ${error.message}`);
            }
        }, 5000);
    });
};
