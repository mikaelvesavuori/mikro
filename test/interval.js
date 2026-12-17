let n = 0;
const id = setInterval(() => {
    console.log("tick", ++n);
    if (n === 3) clearInterval(id);
}, 5);
setTimeout(() => console.log("timeout fired"), 0);
console.log("armed interval");
