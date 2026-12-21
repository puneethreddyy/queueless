
function joinQueue() {
    alert("Welcome to QueueLess!");

    const name = prompt("Enter your name:");

    if (name && name.trim() !== "") {
        alert("Hello " + name + "! Your queue registration will be available soon.");
    }
}

function checkQueue() {
    const token = prompt("Enter your token number (example: QL001):");

    if (token && token.trim() !== "") {
        alert("You entered token: " + token.toUpperCase() +
              "\nLive queue tracking will be connected soon!");
    }
}
