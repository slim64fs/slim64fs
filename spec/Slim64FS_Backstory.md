# Slim64FS  
**Albert Yang**

## BACKSTORY - ME AND EXFAT

Somewhere in the 2003-2004; I had noticed that the biggest problem facing digital cameras was going to be the 4GB limit for file sizes.  I had written to google at the time; and said to them that IMHO; they should create a file system called "Slim64" because more than likely; Microsoft was going to create "FAT64" as FAT32 patents etc. were about to or had expired; and so FAT64 would be their new stranglehold on the world.  How right I was; except the marketing team called it "exFAT".  

As I predicted; the whole world was once again under the Redmond thumb.  With the SD Association on board; everybody; and I mean EVERYBODY was paying the Microsoft tax for the use of their File System.  Google could have saved themselves millions, so could have Apple.  

## DIFFICULTIES AND FRUSTRATION

Let's not even sugar coat it; filesystems are DIFFICULT.  I as a programmer was not (and still am not) capable of programming a file system on my own.  So imagine my frustration when I saw the filesystem exFAT play out exactly as I predicted.  It was inevitable.

## ENTER STAGE LEFT - AI

In September of 2025; ChatGPT claimed a major "jump" in capabilities; the jump from 4.x to 5.0 (alpha, even though they didn't call it that)  It got me thinking; can the new AI finally program Slim64FS?  So I started with my design notes and outline, and started having ChatGPT program.

###  EARLY HIGHS AND LOWS

We were out of the gate fast; ChatGPT having a shiny 5 in front of it; was very confident; and me as the meat in the middle; I went ahead and took code it had; pasted it; and if there were errors; I pasted it back.  Back and Forth; it was slow.  I was surprised when it compiled the first time, and excited!  But that excitement was short lived.  It mounted; it copied, it deleted.  But it couldn't do a rename.  I was stuck, or I should say ChatGPT was stuck.  There were coding errors it couldn't debug; and so by Christmas of 2025; I had all but abandoned the project.  I took note that I was on Phase 3.9 when I mothballed it.

## ENTER STAGE RIGHT - CODEX UPDATE

Something remarkable April 16th, 2026 I saw in my facebook feeds; an announcement that the new Codex was insanely more capable.  3 days later, videos on youtube popped up with titles like "Should you switch from Claude Code to Codex?" and "I just switched from Claude Code to Codex".  I purchased ChatGPT Plus already; and so Codex came with it, so I thought; why not give it a spin.  So on the last weekend of April, 2026, I fired up Codex; gave it my roadmap, and walked away.

###  THE SHOCK

What I came back to was interesting.  It was as I call it a "barf" message; saying that I had used up all my token allotment.  This was shocking to me; as on the youtube videos; they all said that with an attempt to win Claude Code users; for all intent and purpose; you basically had unlimited tokens.  Clearly that was NOT the case.  But you know what was amazing though?  Before the token limit message, the message above read "Phase 10 complete."

Seriously?  From Phase 3.9 to Phase 10; all by itself; completed?  I felt at that moment; that brief electricity of "so, Skynet is true" or "This is the biggest BS I've ever seen."

###  HOW DO YOU VERIFY AN AI?  THAT'S RIGHT, WITH AN AI

So I had just purchased Claude as well earler that day; and so why don't we fire up Claude Code?  So I did; hey Claude Code; Codex thinks it finished phase 3.9 - 10 of Version 1; verify.  

###  PING PONG, CACOPHONY OF DANCES

Claude read the source code and said; "This will not compile; it will not work, I found 71 errors; quite a few fatal."  Good job Claude, but can you fix them?  It answered cheerfully, why yes I can!  And it proceeded to fix all 71 errors (allegedly).  When it finished; it told me as Codex did; you have exhausted your tokens for the day.  My brain tokens ran out as well so I thought; since all three of us ran out of tokens; we'll revisit in the morning.

The next day; Codex had more tokens again!  So you already know what I did...  Here are Claude Code's fixes, take a look.

Codex came back with, "I have spotted 31 errors, some of them fatal.  Would you like me to fix it?"  Why yes; that would be lovely.  And so it proceeded to fix all the errors.

(You already know where this is going)  I of course hopped onto Claude, and asked about Codex's fixes.  Claude Found 6 errors.  Fixed them all. 

I then went back to Codex, and Codex agreed; no more errors.  

#### BIG RED QWEN3.5

I had heard rumors and largely confirmed by Claude that more than likely; Claude and Codex are trained on the same corpus of code; and so their consense is probably normal and doesn't mean there aren't errors; because they both have the same blindspots; (Sin from Adam).  So I ran my source code through Qwen3.5:9b and it found 2 serious errors that both Claude and Codex did not find; so in case you wondered if being trained on a different corpus matters; I can say unequivocally, yes.  Claude was "shocked" but gave credit where credit was due; and proceeded to acknowledge the errors and fix them.


The rest are documented in the version_timeline.md

