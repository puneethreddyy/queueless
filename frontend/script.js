
async function joinQueue() {
    try {
        const response = await fetch("/api/join", {
            method: "POST"
        });

        const data = await response.json();

        if (data.success) {
            alert(
                "Congratulations!\n\n" +
                "Your QueueLess Token: " + data.token +
                "\nToken Number: " + data.number
            );
        } else {
            alert("Could not generate token: " + data.error);
        }
    } catch (error) {
        alert("Unable to connect to QueueLess server!");
        console.error(error);
    }
}

function checkQueue() {
    const token = prompt("Enter your token number (example: QL001):");

    if (token && token.trim() !== "") {
        alert("Queue status checking will be connected next!");
    }
}
