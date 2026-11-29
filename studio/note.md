in studio/zicStudio
resizing the windows doesnt work. We can resize smaller, but resizing bigger show black rectangle on top and bottom which are in the area bigger than the ogiginal size.

in studio/zicStudio
algo visual is not working anymore

in studio/zicStudio
the master button is not clickable, only FX button is, i would like the whole thing to be...

in studio/zicStudio
there is an issue of view refreshing between master and the other views... thing does not get fully refresh, there are still someartifact from previous view.

in studio/zicStudio
the mixer cutom icon is ugly. Need to make the gray rectangle smaller


in studio/zicStudio
we need a way to trigger a sound, with computer keyboard, but i would say also from UI.

in studio/zicStudio
For the engine, the cog is super ugly, also it should be on the right side. And engine label should be properly aligned.

in studio/zicStudio
For FM4, I feel like the algorithm representation is a bit too complicated and could be simplified. Also animation doesnt render so well.

in studio/zicStudio
Need to improve design of kick drum sequencer

in studio/zicStudio
create drum rack engine, using FM1 808/909 engine, sequencer would have multiple drums...

in studio/zicStudio
wavetable engine.

in studio/zicStudio
for whatever reason a note cannot be longer than 8 steps, i want a note to be able to be longer... Also if the note is too long and out of bound, it should restart at the beginning of the screen... Also we need to be able to set 64 steps: 16, 32, 64.

in studio/zicStudio
cpu usage seem mainly to come from the UI. We really need to improve this. It's an audio application!!! If some animation must be remove, let's remove them. Would it be possible to not reprint the window, but only the part which changed? For example for the knob, we print a background square on the area of the knob, and reprint the knob only. FOr the animation, we should maybe reduce them, and slow down there rerendering. For example, for FM algroithm, i think animation are not necessary. Maybe we could even make this FM algrithm smaller and simplified... On the kick there are so much animation, i think this can also be simplified.
But i think most importantly, its this llvmpipe, whould there be a way to not use opengl at all? why do we need opengl for such an app? Look at zic23 or zicXYv2, it use my draw library... would this help? And we would use SFML on to print the framebuffer. After i am not saying we should use it, it is just if it would help. Maybe there are some more modern approach to achieve this...